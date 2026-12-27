/*
 *  Copyright (C) 2025 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */
#include <algorithm>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <amcodec/codec.h>

#include "AMLDisplay.h"
#include "filesystem/SpecialProtocol.h"
#include "platform/linux/SysfsPath.h"
#include "linux/fb.h"
#include "rendering/RenderSystem.h"
#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "utils/RegExp.h"
#include "windowing/GraphicContext.h"

namespace
{
constexpr float FractionalRate(float rate)
{
  return rate / 1.001f;
}
} // unnamed namespace

void FbDestroyCallback(gbm_bo* bo, void* data)
{
  drm_fb* fb = static_cast<drm_fb*>(data);

  if (fb->fb_id > 0)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - removing framebuffer: {}", __FUNCTION__, fb->fb_id);
    int drm_fd = gbm_device_get_fd(gbm_bo_get_device(bo));
    drmModeRmFB(drm_fd, fb->fb_id);
  }

  delete fb;
}

CAMLGBMUtils::CAMLGBMUtils(int fd)
{
  m_device.reset(gbm_create_device(fd));
  if (!m_device)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create GBM device", __FUNCTION__);
    throw std::runtime_error("failed to create GBM device");
  }
}

bool CAMLGBMUtils::CreateSurface(int width, int height, uint32_t format)
{
  m_buffer.reset();
  m_drm_fb = nullptr;

  uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

  // First try modifier-aware surface
  m_surface.reset(gbm_surface_create_with_modifiers(GetDevice(),
                                                    width,
                                                    height,
                                                    format,
                                                    &modifier,
                                                    1));

  // Fallback to legacy create if modifiers are not supported
  if (!m_surface)
  {
    m_surface.reset(gbm_surface_create(GetDevice(),
                                       width,
                                       height,
                                       format,
                                       GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING));
  }

  if (!m_surface)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create surface: {}", __FUNCTION__,
              strerror(errno));
    return false;
  }

  CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - created surface with size {}x{}", __FUNCTION__, width,
            height);

  m_format = format;

  return true;
}

struct drm_fb* CAMLGBMUtils::GetFBFromBo(int fd, struct gbm_bo* bo)
{
  {
    struct drm_fb* fb = static_cast<drm_fb*>(gbm_bo_get_user_data(bo));
    if (fb)
    {
      if (fb->format == m_format)
        return fb;
      else
        FbDestroyCallback(bo, gbm_bo_get_user_data(bo));
    }
  }

  struct drm_fb* fb = new drm_fb;
  fb->format = m_format;

  uint32_t width, height, handles[4] = {0}, strides[4] = {0}, offsets[4] = {0};

  uint64_t modifiers[4] = {0};

  width = gbm_bo_get_width(bo);
  height = gbm_bo_get_height(bo);

  for (int i = 0; i < gbm_bo_get_plane_count(bo); i++)
  {
    handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
    strides[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
    modifiers[i] = gbm_bo_get_modifier(bo);
  }

  uint32_t flags = 0;

  if (modifiers[0] && modifiers[0] != DRM_FORMAT_MOD_INVALID)
    flags |= DRM_MODE_FB_MODIFIERS;

  int ret = drmModeAddFB2WithModifiers(fd, width, height, fb->format, handles, strides, offsets,
                                       modifiers, &fb->fb_id, flags);

  if (ret < 0)
  {
    ret = drmModeAddFB2(fd, width, height, fb->format, handles, strides, offsets, &fb->fb_id,
                        flags);

    if (ret < 0)
    {
      delete (fb);
      CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - failed to add framebuffer: {} ({})", __FUNCTION__,
                strerror(errno), errno);
      return nullptr;
    }
  }

  gbm_bo_set_user_data(bo, fb, FbDestroyCallback);

  return fb;
}

bool CAMLGBMUtils::LockFrontBuffer(int fd)
{
  m_drm_fb = nullptr;
  if (gbm_surface_has_free_buffers(GetSurface()))
  {
    m_buffer.reset(new CGBMSurfaceBuffer(GetSurface()));
    if (m_buffer->Get())
      m_drm_fb = GetFBFromBo(fd, m_buffer->Get());
  }

  return m_drm_fb != nullptr;
}

CAMLDRMUtils::CAMLDRMUtils()
{
  // get drmDevice
  m_fd = aml_get_drmDevice();
  if (m_fd < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - could not get drmDevice", __FUNCTION__);
    throw std::runtime_error("could not get drmDevice");
  }

  /* caps need to be set before allocating connectors, encoders, crtcs, and planes */
  int ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to set universal planes capability: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to set universal planes capability");
  }

  ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_ATOMIC, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to enable DRM client cap of drmDevice: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to enable DRM client cap");
  }

  ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_STEREO_3D, 1);
  if (ret)
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - failed to set stereo 3d capability: {}",
              __FUNCTION__, strerror(errno));

  aml_init_drmDevice();
}

CAMLDRMUtils::~CAMLDRMUtils()
{
  if (m_orig_crtc)
  {
    drmModeSetCrtc(m_fd, m_orig_crtc->crtc_id, m_orig_crtc->buffer_id,
                   m_orig_crtc->x, m_orig_crtc->y, m_resources->connectors,
                   1, &m_orig_crtc->mode);
  }

  drmDropMaster(m_fd);

  CleanAndClose();

  if (m_fd > 0)
    close(m_fd);
}

void CAMLDRMUtils::CleanAndClose()
{
  if (m_resources)
  {
    drmModeFreeResources(m_resources);
    m_resources = nullptr;
  }

  if (m_connector)
  {
    drmModeFreeConnector(m_connector);
    m_connector = nullptr;
  }

  if (m_encoder)
  {
    drmModeFreeEncoder(m_encoder);
    m_encoder = nullptr;
  }

  if (m_crtc)
  {
    drmModeFreeCrtc(m_crtc);
    m_crtc = nullptr;
  }

  if (m_orig_crtc)
  {
    free(m_orig_crtc);
    m_orig_crtc = nullptr;
  }

  if (m_plane)
  {
    drmModeFreePlane(m_plane);
    m_plane = nullptr;
  }

  m_connection = DRM_MODE_DISCONNECTED;
}

void CAMLDRMUtils::aml_init_drmDevice()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  CleanAndClose();

  // get resources of drmDevice
  m_resources = drmModeGetResources(m_fd);
  if (!m_resources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get resources of drmDevice");
  }

  // get connector of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - devices have {:d} connector(s)", __FUNCTION__,
    m_resources->count_connectors);

  for (int i = 0; i < m_resources->count_connectors; i++)
  {
    m_connector = drmModeGetConnector(m_fd, m_resources->connectors[i]);

    if (m_connector == NULL)
      continue;

    // connector state as always connected but encoder_id == 0 if not connected
    m_connection = (m_connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED);

    if (m_connector->connector_type == DRM_MODE_CONNECTOR_HDMIA)
      break;

    drmModeFreeConnector(m_connector);
    m_connector = NULL;
  }
  if (!m_connector)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get connector of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get connector of drmDevice");
  }

  // check if connector of drmDevice is connected
  if (!aml_get_drmDevice_connected())
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

  drmModePlaneResPtr planeResources = drmModeGetPlaneResources(m_fd);
  if (!planeResources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get plane resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get plane resources of drmDevice");
  }

  for (uint32_t i = 0; i < planeResources->count_planes; i++)
  {
    m_plane = drmModeGetPlane(m_fd, planeResources->planes[i]);

    if (m_plane == NULL)
      continue;

    if (get_drmProp(m_plane->plane_id, "type", DRM_MODE_OBJECT_PLANE) == DRM_PLANE_TYPE_PRIMARY)
      break;

    drmModeFreePlane(m_plane);
    m_plane = NULL;
  }
  drmModeFreePlaneResources(planeResources);
  if (!m_plane)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get primary plane of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get primary plane of drmDevice");
  }

  if (aml_get_drmDevice_connected())
    aml_init_drmDevice_display();
}

void CAMLDRMUtils::aml_init_drmDevice_display()
{
  // get encoder of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector[{:d}] is connected with {:d} encoder(s)", __FUNCTION__,
    m_connector->connector_id, m_connector->count_encoders);

  for (int i = 0; i < m_connector->count_encoders; i++)
  {
    m_encoder = drmModeGetEncoder(m_fd, m_connector->encoders[i]);

    if (m_encoder == NULL)
      continue;

    if (m_encoder->encoder_id == m_connector->encoder_id)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using encoder {}", __FUNCTION__, m_encoder->encoder_id);
      break;
    }
    else
    {
      drmModeFreeEncoder(m_encoder);
      m_encoder = NULL;
    }
  }
  if (!m_encoder)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get encoder of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get encoder of drmDevice");
  }

  // get crtc of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - check {:d} crtc(s)", __FUNCTION__, m_resources->count_crtcs);

  for (int i = 0; i < m_resources->count_crtcs; i++)
  {
    m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[i]);

    if (m_crtc == NULL)
      continue;

    if (m_encoder->possible_crtcs & (1 << i) && m_crtc->crtc_id == m_encoder->crtc_id)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using crtc {}", __FUNCTION__, m_crtc->crtc_id);
      m_crtcIndex = i;
      break;
    }
    else
    {
      drmModeFreeCrtc(m_crtc);
      m_crtc = NULL;
    }
  }
  if (!m_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get crtc of drmDevice");
  }

  m_orig_crtc = static_cast<drmModeCrtcPtr>(malloc(sizeof(drmModeCrtc)));
  if (!m_orig_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to create backup of current crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get create backup of current crtc of drmDevice");
  }
  memcpy(m_orig_crtc, m_crtc, sizeof(drmModeCrtc));

  drmSetMaster(m_fd);
}

void CAMLDRMUtils::aml_set_framebuffer_resolution(unsigned int width,
                                                  unsigned int height,
                                                  std::string framebuffer_name)
{
  int fd0;
  std::string framebuffer = "/dev/" + framebuffer_name;

  if ((fd0 = open(framebuffer.c_str(), O_RDWR)) >= 0)
  {
    struct fb_var_screeninfo vinfo;

    if (ioctl(fd0, FBIOGET_VSCREENINFO, &vinfo) == 0)
    {
      if (width != vinfo.xres || height != vinfo.yres)
      {
        vinfo.xres = width;
        vinfo.yres = height;
        vinfo.xres_virtual = width;
        vinfo.yres_virtual = height * 2;
        vinfo.bits_per_pixel = 32;
        vinfo.activate = FB_ACTIVATE_ALL;
        ioctl(fd0, FBIOPUT_VSCREENINFO, &vinfo);
      }
    }
    close(fd0);
  }
}

void CAMLDRMUtils::aml_drmDevice_vsync()
{
  if (m_fd != -1 && aml_get_drmDevice_connected())
  {
    drmVBlank vbl = {};
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 1;
    drmWaitVBlank(m_fd, &vbl);
  }
}

// get drmDevice
int CAMLDRMUtils::aml_get_drmDevice()
{
  int fd = -1;
  int numDevices = drmGetDevices2(0, nullptr, 0);
  if (numDevices <= 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - no drm devices found: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - drm devices found: {:d}", __FUNCTION__, numDevices);

  std::vector<drmDevicePtr> devices(numDevices);

  int ret = drmGetDevices2(0, devices.data(), devices.size());
  if (ret < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - drmGetDevices2 return an error: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  for (const auto device : devices)
  {
    if (!(device->available_nodes & 1 << DRM_NODE_PRIMARY))
      continue;

    if (fd >= 0)
      close(fd);

    fd = open(device->nodes[DRM_NODE_PRIMARY], O_RDWR | O_CLOEXEC);
    if (fd < 0)
      continue;

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using DRM device {}", __FUNCTION__, device->nodes[DRM_NODE_PRIMARY]);

    break;
  }

  drmFreeDevices(devices.data(), devices.size());

  return fd;
}

// get current mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode = "";
  std::string default_mode = "dummy_l";

  if (!aml_get_drmDevice_connected())
  {
    mode.assign(default_mode);
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected, use default mode '{}'", __FUNCTION__, mode);
    return mode;
  }

  mode = static_cast<std::string>(m_crtc->mode.name);

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - current mode: {}", __FUNCTION__, mode);

  return mode;
}

// get all modes of current connected device
std::string CAMLDRMUtils::aml_get_drmDevice_modes(void)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string modes ="";

  if (!m_connector)
    return modes;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    if (m_connector->modes[i].flags & DRM_MODE_FLAG_3D_MASK)
      continue;

    std::string mode = static_cast<std::string>(m_connector->modes[i].name);
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode[{:d}]: {}", __FUNCTION__, i, mode);
    modes += mode + "\n";
  }

  return modes;
}

// get the 3D modes of the connector in the disp_cap_3d form, e.g. "1080p24hz FramePacking"
std::string CAMLDRMUtils::aml_get_drmDevice_3d_modes()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::vector<std::pair<std::string, std::string>> modes3d;
  std::string modes;

  if (!m_connector)
    return modes;

  for (int i = 0; i < m_connector->count_modes; i++)
  {
    std::string format;
    switch (m_connector->modes[i].flags & DRM_MODE_FLAG_3D_MASK)
    {
      case DRM_MODE_FLAG_3D_FRAME_PACKING:
        format = " FramePacking";
        break;
      case DRM_MODE_FLAG_3D_TOP_AND_BOTTOM:
        format = " TopBottom";
        break;
      case DRM_MODE_FLAG_3D_SIDE_BY_SIDE_HALF:
        format = " SidebySide";
        break;
      default:
        continue;
    }

    const std::string name = m_connector->modes[i].name;
    auto it = std::find_if(modes3d.begin(), modes3d.end(),
                           [&name](const auto& mode) { return mode.first == name; });
    if (it == modes3d.end())
      modes3d.emplace_back(name, format);
    else if (it->second.find(format) == std::string::npos)
      it->second += format;
  }

  for (const auto& [name, formats] : modes3d)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - 3D mode: {}{}", __FUNCTION__, name, formats);
    modes += name + formats + "\n";
  }

  return modes;
}

// set mode of drmDevice
bool CAMLDRMUtils::aml_set_drmDevice_mode(const RESOLUTION_INFO &res, std::string mode,
  const RenderStereoMode stereo_mode, std::string framebuffer_name, bool force_mode_switch,
  bool hotplug_mode_switch, bool modeset_mode_switch)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  const bool _hotplug_mode_switch = hotplug_mode_switch && m_connector && m_connector->count_modes > 1;
  const bool _force_mode_switch = force_mode_switch || _hotplug_mode_switch;

  m_width = res.iWidth;
  m_height = res.iHeight;
  m_ScreenWidth = res.iScreenWidth;
  m_ScreenHeight = stereo_mode == RenderStereoMode::HARDWAREBASED ? res.iHeight : res.iScreenHeight;

  if (_force_mode_switch)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {} (forced mode switch)", __FUNCTION__, mode.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  if (!aml_get_drmDevice_connected() && !_hotplug_mode_switch)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);
    ret = true;
    return ret;
  }

  if (!m_crtc && _force_mode_switch)
  {
    if (m_resources && m_resources->count_crtcs > 0)
    {
      m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[0]);
      m_crtcIndex = 0;
    }

    if (!m_crtc)
    {
      CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get CRTC for forced mode switch", __FUNCTION__);
      if (_force_mode_switch)
        set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);
      aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);
      return false;
    }
  }

  ret = aml_set_drmDevice_active(mode, stereo_mode,
                                 _force_mode_switch || modeset_mode_switch, true);

  if (ret && _hotplug_mode_switch)
  {
    drmModeConnectorPtr connector = drmModeGetConnector(m_fd, m_connector->connector_id);
    if (connector)
    {
      m_connection = connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
      drmModeFreeConnector(connector);
    }
  }

  if (ret)
  {
    if (_force_mode_switch)
      set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);

    aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - finished set drmDevice mode", __FUNCTION__);
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode", __FUNCTION__);

  return ret;
}

int CAMLDRMUtils::get_drmProp(
    unsigned int id, std::string name, unsigned int obj_type, void* data, int* data_len)
{
  int ret = -1;
  unsigned int i;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return ret;

  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return ret;
  }

  for (i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (data && data_len && (prop->flags & DRM_MODE_PROP_BLOB))
      {
        drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(m_fd, props->prop_values[i]);

        if (!blob)
        {
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get blob data for property '{}'",
                    __FUNCTION__, prop->name);
          drmModeFreeProperty(prop);
          break;
        }

        int copy_len = static_cast<int>(blob->length);
        if (copy_len > *data_len)
        {
          CLog::Log(LOGWARNING,
                    "CAMLDRMUtils::{} - blob property '{}' truncated, "
                    "blob size: {}, buffer size: {}",
                    __FUNCTION__, prop->name, blob->length, *data_len);
          copy_len = *data_len;
        }

        memcpy(data, blob->data, copy_len);
        *data_len = static_cast<int>(blob->length);
        ret = static_cast<int>(blob->id);

        CLog::Log(LOGDEBUG,
                  "CAMLDRMUtils::{} - get blob property '{}', "
                  "blob id: {}, length: {}",
                  __FUNCTION__, prop->name, blob->id, blob->length);

        drmModeFreePropertyBlob(blob);
      }
      else
      {
        ret = (int)props->prop_values[i];
        CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - get property '{}', value: {:d}",
                  __FUNCTION__, prop->name, ret);
      }

      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
  return ret;
}

void CAMLDRMUtils::set_drmProp(unsigned int id, std::string name,
  unsigned int obj_type, unsigned int value, drmModeAtomicReqPtr req)
{
  unsigned int i;
  int res;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return;

  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return;
  }

  for(i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (req == NULL)
      {
        if ((res = drmModeObjectSetProperty(m_fd, id, obj_type, props->props[i], value)) != 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to set property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }
      else
      {
        if ((res = drmModeAtomicAddProperty(req, id, props->props[i], value)) < 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to add property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }

      CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - set property '{}', value: {:d}", __FUNCTION__, prop->name, value);
      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
}

// get a property
int CAMLDRMUtils::aml_get_drmProperty(std::string name,
                                      unsigned int obj_type,
                                      void* data,
                                      int* data_len)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int ret = -1;
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        ret = get_drmProp(id, name, obj_type, data, data_len);
        [[fallthrough]];
      default:
        return ret;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return ret;
  }

  ret = get_drmProp(id, name, obj_type, data, data_len);

  return ret;
}

// set a property
void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        set_drmProp(id, name, obj_type, value, NULL);
        [[fallthrough]];
      default:
        return;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return;
  }

  set_drmProp(id, name, obj_type, value, NULL);
}

void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  uint32_t mode_blobid = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);
    return;
  }

  if (drmModeCreatePropertyBlob(m_fd, value.c_str(), value.size(), &mode_blobid))
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
    return;
  }

  aml_set_drmProperty(name, obj_type, mode_blobid);
}

// get modes count and status if current device is connected
int CAMLDRMUtils::aml_get_drmDevice_modes_count(drmModeConnection *connection)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int mode_count = 0;

  if (connection)
    *connection = m_connection;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  mode_count = m_connector->count_modes;

  return mode_count;
}

// get preferred mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_preferred_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode, modes = "";

  if (!aml_get_drmDevice_connected())
    return mode;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    if (m_connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
    {
      mode.assign(m_connector->modes[i].name);
      break;
    }
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

bool CAMLDRMUtils::aml_set_drmDevice_active(std::string mode,
  const RenderStereoMode stereo_mode, bool force_mode_switch, bool active)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  drmModeModeInfoPtr drmDevicemode = NULL;
  drmModeModeInfo syntheticMode = {};
  uint32_t stereoFlag = 0;
  if (stereo_mode == RenderStereoMode::HARDWAREBASED)
    stereoFlag = DRM_MODE_FLAG_3D_FRAME_PACKING;
  else if (stereo_mode == RenderStereoMode::SPLIT_VERTICAL)
    stereoFlag = DRM_MODE_FLAG_3D_SIDE_BY_SIDE_HALF;
  else if (stereo_mode == RenderStereoMode::SPLIT_HORIZONTAL)
    stereoFlag = DRM_MODE_FLAG_3D_TOP_AND_BOTTOM;

  const bool mode_switch_required =
      force_mode_switch || !StringUtils::EqualsNoCase(aml_get_drmDevice_mode(), mode) ||
      (m_crtc && (m_crtc->mode.flags & DRM_MODE_FLAG_3D_MASK) != stereoFlag);

  if (mode_switch_required)
  {
    for (int i = 0; i < m_connector->count_modes; i++)
    {
      if (m_connector->modes[i].flags & DRM_MODE_FLAG_3D_MASK)
        continue;

      std::string connector_mode = static_cast<std::string>(m_connector->modes[i].name);
      if (StringUtils::EqualsNoCase(connector_mode, mode))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - use mode[{:d}]: {}", __FUNCTION__, i, connector_mode);
        drmDevicemode = &m_connector->modes[i];
        break;
      }
    }
  }

  if (drmDevicemode && stereo_mode == RenderStereoMode::HARDWAREBASED)
  {
    syntheticMode = *drmDevicemode;
    syntheticMode.clock       *= 2;
    syntheticMode.vdisplay    += syntheticMode.vtotal;
    syntheticMode.vsync_start += syntheticMode.vtotal;
    syntheticMode.vsync_end   += syntheticMode.vtotal;
    syntheticMode.vtotal      *= 2;
    drmDevicemode = &syntheticMode;
  }

  if (drmDevicemode)
  {
    if (drmDevicemode != &syntheticMode)
      syntheticMode = *drmDevicemode;
    syntheticMode.flags = (syntheticMode.flags & ~DRM_MODE_FLAG_3D_MASK) | stereoFlag;
    drmDevicemode = &syntheticMode;
  }

  if (!mode_switch_required)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode {} is already set", __FUNCTION__, mode);
    return true;
  }

  if (drmDevicemode != NULL)
  {
    uint32_t mode_blobid = 0;
    drmModeAtomicReqPtr req = drmModeAtomicAlloc();

    if (req)
    {
      set_drmProp(m_connector->connector_id, "CRTC_ID", DRM_MODE_OBJECT_CONNECTOR, m_crtc->crtc_id, req);

      if (drmModeCreatePropertyBlob(m_fd, drmDevicemode, sizeof(*drmDevicemode), &mode_blobid))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
        drmModeAtomicFree(req);
        return false;
      }

      set_drmProp(m_crtc->crtc_id, "MODE_ID", DRM_MODE_OBJECT_CRTC, mode_blobid, req);
      set_drmProp(m_crtc->crtc_id, "ACTIVE", DRM_MODE_OBJECT_CRTC, active ? 1 : 0, req);

      ret = (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0);
      if (!ret)
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode: {}", __FUNCTION__, drmDevicemode->name);
      else
        m_crtc->mode = *drmDevicemode;

      drmModeAtomicFree(req);
      drmModeDestroyPropertyBlob(m_fd, mode_blobid);
    }
    else
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to allocate atomic request", __FUNCTION__);
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to find mode {}", __FUNCTION__, mode);

  return ret;
}

// a same-mode commit needs a modeset when the kernel refuses it without ALLOW_MODESET and
// accepts it with ALLOW_MODESET; any other answer leaves the display as it is
bool CAMLDRMUtils::aml_drmDevice_needs_modeset()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);

  if (!aml_get_drmDevice_connected() || !m_connector || !m_crtc)
    return false;

  int ret = aml_test_drmDevice_active(0);
  if (ret == 0)
    return false;

  if (ret != -EINVAL)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - test commit failed: {:d}", __FUNCTION__, ret);
    return false;
  }

  ret = aml_test_drmDevice_active(DRM_MODE_ATOMIC_ALLOW_MODESET);
  if (ret != 0)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - test commit with modeset failed: {:d}", __FUNCTION__,
              ret);
    return false;
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - display needs a modeset at the current mode", __FUNCTION__);
  return true;
}

// the committed mode blob, not the connector's mode list: 3D frame packing commits a synthetic mode
int CAMLDRMUtils::aml_test_drmDevice_active(uint32_t flags)
{
  const int modeBlobId = get_drmProp(m_crtc->crtc_id, "MODE_ID", DRM_MODE_OBJECT_CRTC);
  if (modeBlobId <= 0)
    return -ENOENT;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return -ENOMEM;

  set_drmProp(m_connector->connector_id, "CRTC_ID", DRM_MODE_OBJECT_CONNECTOR, m_crtc->crtc_id,
              req);
  set_drmProp(m_crtc->crtc_id, "MODE_ID", DRM_MODE_OBJECT_CRTC, modeBlobId, req);
  set_drmProp(m_crtc->crtc_id, "ACTIVE", DRM_MODE_OBJECT_CRTC, 1, req);

  const int ret = drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_TEST_ONLY | flags, nullptr);
  drmModeAtomicFree(req);

  return ret;
}

bool CAMLDRMUtils::SupportsFormat(drmModePlane *plane, uint32_t format)
{
  for (uint32_t i = 0; i < plane->count_formats; i++)
    if (plane->formats[i] == format)
      return true;

  return false;
}

void CAMLDRMUtils::FlipPage(uint32_t fb_id)
{
  if (!aml_get_drmDevice_connected())
    return;

  if (!m_plane || !m_crtc)
    return;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return;

  set_drmProp(m_plane->plane_id, "FB_ID", DRM_MODE_OBJECT_PLANE , fb_id, req);
  set_drmProp(m_plane->plane_id, "CRTC_ID", DRM_MODE_OBJECT_PLANE , m_crtc->crtc_id, req);
  set_drmProp(m_plane->plane_id, "SRC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_W", DRM_MODE_OBJECT_PLANE , m_width << 16, req);
  set_drmProp(m_plane->plane_id, "SRC_H", DRM_MODE_OBJECT_PLANE , m_height << 16, req);
  set_drmProp(m_plane->plane_id, "CRTC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_W", DRM_MODE_OBJECT_PLANE , m_ScreenWidth, req);
  set_drmProp(m_plane->plane_id, "CRTC_H", DRM_MODE_OBJECT_PLANE , m_ScreenHeight, req);

  if (m_inFenceFd != -1)
  {
    set_drmProp(m_crtc->crtc_id, "OUT_FENCE_PTR", DRM_MODE_OBJECT_CRTC , reinterpret_cast<uint64_t>(&m_outFenceFd), req);
    set_drmProp(m_plane->plane_id, "IN_FENCE_FD", DRM_MODE_OBJECT_PLANE , m_inFenceFd, req);
  }

  if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL))
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to make drmDevice atomic commit", __FUNCTION__);

  if (m_inFenceFd != -1)
  {
    close(m_inFenceFd);
    m_inFenceFd = -1;
  }

  drmModeAtomicFree(req);
}

CAMLDisplay::CAMLDisplay()
:  m_amlDRMUtils(new CAMLDRMUtils)
,  m_stereo_mode(RenderStereoMode::UNDEFINED)
{
}

void CAMLDisplay::aml_refresh_display_caps()
{
  // built locally so a stream opening during the update cannot see empty caps
  // refresh HDR capabilities
  CHDRCapabilities caps;
  int hdr_cap = m_amlDRMUtils->aml_get_drmProperty("hdr_cap", DRM_MODE_OBJECT_CONNECTOR);
  int dv_cap = m_amlDRMUtils->aml_get_drmProperty("dv_cap", DRM_MODE_OBJECT_CONNECTOR);

  hdr_cap = hdr_cap < 0 ? 0 : hdr_cap;
  dv_cap = dv_cap < 0 ? 0 : dv_cap;

  if (hdr_cap & (HDR10_CAP | SMPTE_ST_2084_CAP))
    caps.SetHDR10();

  if (hdr_cap & HDR10_PLUS_CAP)
    caps.SetHDR10Plus();

  if (hdr_cap & HLG_CAP)
    caps.SetHLG();

  // refresh DV capability
  if (dv_cap)
    caps.SetDolbyVision();

  if (dv_cap & DV_2160p60Hz)
    caps.SetDolbyVision4k60();

  if (dv_cap & DV_RGB_444_8BIT)
    caps.SetDolbyVisionTVLED();

  if (dv_cap & LL_YCbCr_422_12BIT)
    caps.SetDolbyVisionPlayerLED();

  m_hdr_caps = caps;

  // refresh display widescreen
  bool is_widescreen = true;
  CSysfsPath edid{"/sys/class/amhdmitx/amhdmitx0/edid"};

  if (edid.Exists())
  {
    std::string valstr = edid.Get<std::string>().value_or("");
    size_t pos = valstr.find("Physical size(mm):");
    if (pos != std::string::npos)
    {
      int width_mm = 0, height_mm = 0;
      sscanf(valstr.c_str() + pos, "Physical size(mm): %d x %d", &width_mm, &height_mm);
      if (width_mm > 0 && height_mm > 0)
      {
          float ratio = static_cast<float>(width_mm) / height_mm;
          // 16:9 range (with some tolerance)
          is_widescreen = (ratio > 1.65f) ? 1 : 0;
          CLog::Log(LOGDEBUG, "AMLUtils: display {} wide screen ({}x{}mm)",
            is_widescreen ? "is" : "is not", width_mm, height_mm);
      }
    }
  }

  m_is_widescreen = is_widescreen;

  CSysfsPath preferred_mode{"/sys/class/amhdmitx/amhdmitx0/preferred_mode"};
  m_preferredMode =
    preferred_mode.Exists() ? preferred_mode.Get<std::string>().value_or("") : "";
  StringUtils::Trim(m_preferredMode);

  m_support_3d = !m_amlDRMUtils->aml_get_drmDevice_3d_modes().empty();
}

bool CAMLDisplay::set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch,
  bool modeset_mode_switch)
{
  const bool result = set_display_resolution(res, framebuffer_name, stereo_mode, force_mode_switch,
                                             hotplug_mode_switch, modeset_mode_switch);
  m_stereo_mode = stereo_mode;

  if ((aml_get_cpufamily_id() < AML_T7 || aml_get_cpufamily_id() == AML_S4) &&
      stereo_mode != RenderStereoMode::OFF)
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);

  return result;
}

bool CAMLDisplay::set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch,
  bool modeset_mode_switch)
{
  std::string mode = res.strId.c_str();
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  std::string mode_options;

  if (_mode.size() > 1)
  {
    mode = _mode[0];
    unsigned int i = 1;
    while(i < (_mode.size() - 1))
    {
      if (i > 1)
        mode_options.append(" ");
      mode_options.append(_mode[i]);
      i++;
    }
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {} ({})", __FUNCTION__, mode.c_str(), mode_options.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  return m_amlDRMUtils->aml_set_drmDevice_mode(
      res, mode, stereo_mode, framebuffer_name, force_mode_switch, hotplug_mode_switch,
      modeset_mode_switch);
}

std::string CAMLDisplay::aml_get_preferred_mode()
{
  std::string mode = "";

  CSysfsPath cmdline{"/proc/cmdline"};
  if (cmdline.Exists())
  {
    std::vector<std::string> cmdlinestr = StringUtils::Split(cmdline.Get<std::string>().value_or(""), " ");

    for (std::vector<std::string>::const_reverse_iterator item = cmdlinestr.rbegin(); item != cmdlinestr.rend(); ++item)
    {
      std::vector<std::string> itemstr = StringUtils::Split(*item, "=");
      if (itemstr.size() == 2)
      {
        std::string key = itemstr.front();
        std::string value = itemstr.back();
        if (StringUtils::EqualsNoCase(key, "vout"))
        {
          std::vector<std::string> vout = StringUtils::Split(value, ",");
          if (vout.size() > 0)
          {
            mode.assign(vout.front());
            break;
          }
        }
      }
    }
  }

  if (mode.empty())
    mode = m_amlDRMUtils->aml_get_drmDevice_preferred_mode();

  CLog::Log(LOGDEBUG, "CAMLDisplay::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

bool CAMLDisplay::aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res)
{
  int width = 0, height = 0, rrate = 60;
  char smode[2] = { 0 };

  if (!res)
    return false;

  res->iWidth = 0;
  res->iHeight= 0;

  if(!mode)
    return false;

  const bool nativeGui = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  std::string fromMode = mode;
  StringUtils::Trim(fromMode);
  // strips, for example, 720p* to 720p
  // the * indicate the 'native' mode of the display
  if (StringUtils::EndsWith(fromMode, "*"))
    fromMode.erase(fromMode.size() - 1);

  if (sscanf(fromMode.c_str(), "%dx%dp%dhz", &width, &height, &rrate) == 3)
  {
    *smode = 'p';
  }
  else if (sscanf(fromMode.c_str(), "%d%1[ip]%dhz", &height, smode, &rrate) >= 2)
  {
    switch (height)
    {
      case 480:
      case 576:
        width = 720;
        break;
      case 720:
        width = 1280;
        break;
      case 1080:
        width = 1920;
        break;
      case 2160:
        width = 3840;
        break;
    }
  }
  else if (sscanf(fromMode.c_str(), "%dcvbs", &height) == 1)
  {
    width = 720;
    *smode = 'i';
    rrate = (height == 576) ? 50 : 60;
  }
  else if (sscanf(fromMode.c_str(), "4k2k%d", &rrate) == 1)
  {
    width = 3840;
    height = 2160;
    *smode = 'p';
  }
  else if (StringUtils::EqualsNoCase(fromMode, "dummy_l"))
  {
    width = 1920;
    height = 1080;
    rrate = 60;
    *smode = 'p';
  }
  else
  {
    return false;
  }

  res->iWidth  = std::min(nativeGui ? width  : (width  <= 1920 ? width  : width  / 2), 3840);
  res->iHeight = std::min(nativeGui ? height : (height <= 1080 ? height : height / 2), 2160);
  res->iScreenWidth = width;
  res->iScreenHeight = height;
  res->dwFlags = (*smode == 'p') ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;

  switch (rrate)
  {
    case 23:
    case 29:
    case 59:
      res->fRefreshRate = FractionalRate(rrate + 1);
      break;
    default:
      res->fRefreshRate = (float)rrate;
      break;
  }

  res->bFullScreen   = true;
  res->iSubtitles    = (int)(0.965 * res->iHeight);
  res->fPixelRatio   = 1.0f;

  // Fix pixel ratio when 4:3 resolution is used on wide screen
  // 1440 and 2880 wide sd modes span the same picture as 720 wide ones
  const float res_ratio = static_cast<float>(res->iScreenWidth) / res->iScreenHeight;
  const bool native16x10 = res_ratio > 1.55f && fromMode == m_preferredMode;
  if (res_ratio < 1.65f && m_is_widescreen && !native16x10)
    res->fPixelRatio = (16.0f / 9.0f) / res_ratio;
  else if (res_ratio > 1.8f && res->iScreenHeight <= 576)
    res->fPixelRatio = (m_is_widescreen ? 16.0f / 9.0f : 4.0f / 3.0f) * res->iHeight / res->iWidth;

  res->strId         = fromMode;
  res->strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res->iScreenWidth, res->iScreenHeight, res->fRefreshRate,
    res->dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");

  if (fromMode.find("FramePacking") != std::string::npos)
  {
    res->iBlanking   = res->iScreenHeight == 1080 ? 45 : 30;
    res->dwFlags |= D3DPRESENTFLAG_MODE3DFP;
  }

  if (fromMode.find("TopBottom") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DTB;

  if (fromMode.find("SidebySide") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DSBS;

  return res->iWidth > 0 && res->iHeight> 0;
}

bool CAMLDisplay::aml_get_native_resolution(RESOLUTION_INFO *res)
{
  std::string mode = m_amlDRMUtils->aml_get_drmDevice_mode();
  bool result = aml_mode_to_resolution(mode.c_str(), res);

  if (m_amlDRMUtils->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1 &&
      res->fRefreshRate == floor(res->fRefreshRate))
    res->fRefreshRate = FractionalRate(res->fRefreshRate);

  return result;
}

bool CAMLDisplay::aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions)
{
  std::string valstr, addstr;

  valstr = m_amlDRMUtils->aml_get_drmDevice_modes();

  if (aml_display_support_3d())
  {
    CSysfsPath user_dcapfile_3d{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap_3d")};
    if (!user_dcapfile_3d.Exists())
      valstr += "\n" + m_amlDRMUtils->aml_get_drmDevice_3d_modes();
    else
      valstr += "\n" + user_dcapfile_3d.Get<std::string>().value_or("");
  }


  std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");
  const bool vesaEnabled = CSysfsPath{"/flash/vesa.enable"}.Exists();
  const std::string activeMode = m_amlDRMUtils->aml_get_drmDevice_mode();
  const std::string bootMode = aml_get_preferred_mode();

  // newer kernels list the 1000/1001 modes themselves, e.g. 1080p59hz
  auto connectorHasMode = [this, &probe_str](const RESOLUTION_INFO& wanted)
  {
    RESOLUTION_INFO mode;
    for (const auto& name : probe_str)
    {
      if (aml_mode_to_resolution(name.c_str(), &mode) &&
          mode.iScreenWidth == wanted.iScreenWidth && mode.iScreenHeight == wanted.iScreenHeight &&
          mode.dwFlags == wanted.dwFlags && mode.fRefreshRate == wanted.fRefreshRate)
        return true;
    }
    return false;
  };

  resolutions.clear();
  RESOLUTION_INFO res;
  for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
  {
    // the driver marks VESA modes with a trailing V
    if (!vesaEnabled && StringUtils::EndsWith(*i, "V") && *i != m_preferredMode &&
        *i != activeMode && *i != bootMode)
      continue;

    if (((StringUtils::StartsWith(i->c_str(), "4k2k")) && (aml_support_h264_4k2k() > AML_NO_H264_4K2K)) || !(StringUtils::StartsWith(i->c_str(), "4k2k")))
    {
      if (aml_mode_to_resolution(i->c_str(), &res))
      {
        // skip 'dummy_l' resolution when HDMI is connected
        if (StringUtils::EqualsNoCase(i->c_str(), "dummy_l") && resolutions.size() > 0)
          continue;
        else
          resolutions.push_back(res);

        // Add fractional frame rates: 23.976, 29.97 and 59.94 Hz
        switch ((int)res.fRefreshRate)
        {
          case 24:
          case 30:
          case 60:
            res.fRefreshRate = FractionalRate(res.fRefreshRate);
            // the 1000/1001 variant of a vesa mode (suffix V) is no cea mode
            if (!StringUtils::EndsWith(res.strId, "V") && connectorHasMode(res))
              break;
            res.strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res.iScreenWidth, res.iScreenHeight, res.fRefreshRate,
              res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");
            resolutions.push_back(res);
            break;
        }
      }
    }
  }
  return resolutions.size() > 0;
}
