/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "HdrSubtitleRuntime.h"

#include "Service.h"
#include "ServiceBroker.h"
#include "addons/addoninfo/AddonInfo.h"
#include "addons/addoninfo/AddonInfoBuilder.h"
#include "addons/addoninfo/AddonType.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindow.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/WindowIDs.h"
#include "interfaces/generic/ScriptInvocationManager.h"
#include "messaging/ApplicationMessenger.h"
#include "settings/HdrAdaptiveSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/ISettingCallback.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "utils/JSONVariantWriter.h"
#include "utils/Variant.h"
#include "utils/log.h"

#include <atomic>
#include <cstdint>
#include <utility>

namespace
{
class CHdrSubtitleRuntime final : public ISettingCallback
{
public:
  static CHdrSubtitleRuntime& Get()
  {
    static CHdrSubtitleRuntime instance;
    return instance;
  }

  bool Equipped() const
  {
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    return settings->GetSetting("subtitles.hdradaptiveadaptiveenabled") &&
           XFILE::CFile::Exists(HDR_ADAPTIVE::SCRIPT, false);
  }

  void Start()
  {
    if (!Equipped())
      return;
    if (m_listening)
      return;
    auto* manager = CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager();
    m_queued = false;
    SettingsContainer ids;
    for (const auto key : HDR_ADAPTIVE::KEYS)
      ids.emplace(std::string(HDR_ADAPTIVE::PREFIX).append(key));
    manager->RegisterCallback(this, ids);
    m_listening = true;
    Refresh();
  }

  void Refresh()
  {
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    if (!settings->GetBool("subtitles.hdradaptiveadaptiveenabled"))
    {
      StopWorker();
      return;
    }
    const auto snapshot = Publish();
    auto& scripts = CScriptInvocationManager::GetInstance();
    if (m_handle >= 0 && scripts.IsRunning(m_handle))
      return;
    if (!snapshot.empty())
    {
      // Use the same CPython service context as a regular Kodi service. This
      // descriptor exists only for this invocation: it is never registered
      // with the add-on manager/database and owns no preferences or UI.
      ADDON::CAddonInfoBuilderFromDB descriptor;
      descriptor.SetId("kodi.system.hdrsubtitles");
      descriptor.SetName("Kodi HDR subtitles");
      descriptor.SetPath(CSpecialProtocol::TranslatePath("special://xbmc/system/hdrsubtitles/"));
      descriptor.SetLibName("service.py");
      descriptor.SetExtensions(ADDON::CAddonType{ADDON::AddonType::SERVICE});
      descriptor.SetDependencies({ADDON::DependencyInfo{"xbmc.python", ADDON::CAddonVersion{},
                                                        ADDON::CAddonVersion("3.0.0"), false}});
      auto context = std::make_shared<ADDON::CService>(descriptor.get());
      const auto generation = std::to_string(++m_generation);
      m_handle = scripts.ExecuteAsync(HDR_ADAPTIVE::SCRIPT, context,
                                      {HDR_ADAPTIVE::SCRIPT, snapshot, generation});
      if (m_handle >= 0)
        CLog::Log(LOGINFO, "HDR subtitles: started private service invocation {} (generation {})",
                  m_handle, m_generation);
    }
    if (m_handle < 0)
    {
      CLog::Log(LOGERROR, "HDR subtitles: failed to start the firmware controller");
    }
  }

  void Stop()
  {
    if (!m_listening.exchange(false))
      return;
    m_queued = false;
    CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager()->UnregisterCallback(
        this);
    StopWorker();
  }

  void StopWorker()
  {
    const int handle = std::exchange(m_handle, -1);
    if (handle < 0)
      return;
    if (auto* gui = CServiceBroker::GetGUI())
    {
      if (auto* home = gui->GetWindowManager().GetWindow(WINDOW_HOME))
        home->SetProperty("AdaptiveHDRSubtitles.CoreStoppedThrough", std::to_string(m_generation));
    }
    CLog::Log(LOGINFO, "HDR subtitles: stopping private service invocation {} (generation {})",
              handle, m_generation);
    // Do not hold service/settings locks while Python clears the subtitle target and closes its parser.
    // CPythonInvoker::stop waits for script finalization. The invocation manager
    // performs its own thread bookkeeping after this stop request returns.
    CScriptInvocationManager::GetInstance().Stop(handle);
    if (auto* gui = CServiceBroker::GetGUI())
    {
      if (auto* home = gui->GetWindowManager().GetWindow(WINDOW_HOME))
      {
        home->SetProperty(HDR_ADAPTIVE::SNAPSHOT, "");
        home->SetProperty("AdaptiveHDRSubtitles.CoreRuntimeReady", "");
      }
    }
  }

  void OnSettingChanged(const std::shared_ptr<const CSetting>&) override
  {
    // This callback may run under a setting's writer lock, including on an RPC
    // thread. Do not read other settings, acquire a GUI lock or wait here.
    if (m_listening && !m_queued.exchange(true))
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, 0, 0, &m_dispatch);
  }

private:
  std::string Publish() const
  {
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    CVariant values(CVariant::VariantTypeObject);
    for (const auto key : HDR_ADAPTIVE::KEYS)
    {
      const auto id = std::string(HDR_ADAPTIVE::PREFIX).append(key);
      const auto setting = settings->GetSetting(id);
      if (!setting)
        return {};
      if (setting->GetType() == SettingType::Boolean)
        values[id] = std::static_pointer_cast<CSettingBool>(setting)->GetValue();
      else if (setting->GetType() == SettingType::Integer)
        values[id] = std::static_pointer_cast<CSettingInt>(setting)->GetValue();
      else
        return {};
    }
    std::string json;
    if (!CJSONVariantWriter::Write(values, json, true))
      return {};
    if (auto* gui = CServiceBroker::GetGUI())
    {
      if (auto* home = gui->GetWindowManager().GetWindow(WINDOW_HOME))
        home->SetProperty(HDR_ADAPTIVE::SNAPSHOT, json);
    }
    return json;
  }

  // The messenger retains this pointer until dispatch; the runtime is a process
  // singleton. An old queued message can only publish the current profile.
  KODI::MESSAGING::ThreadMessageCallback m_dispatch{
      [](void* ptr)
      {
        auto& self = *static_cast<CHdrSubtitleRuntime*>(ptr);
        if (self.m_queued.exchange(false) && self.m_listening)
          self.Refresh();
      },
      this};
  uint64_t m_generation{0};
  int m_handle{-1}; // Owned by the application/profile lifecycle thread.
  std::atomic_bool m_listening{false};
  std::atomic_bool m_queued{false};
};
} // unnamed namespace

void HDR_ADAPTIVE::StartRuntime()
{
  CHdrSubtitleRuntime::Get().Start();
}

void HDR_ADAPTIVE::StopRuntime()
{
  CHdrSubtitleRuntime::Get().Stop();
}
