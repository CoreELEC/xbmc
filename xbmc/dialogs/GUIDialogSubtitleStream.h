/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "dialogs/GUIDialogSelect.h"
#include "settings/lib/ISettingCallback.h"
#include "utils/ILocalizer.h"

#include <atomic>
#include <map>
#include <memory>
#include <vector>

class CGUIControlBaseSetting;
class CSetting;

class CGUIDialogSubtitleStream final : public CGUIDialogSelect,
                                       private ISettingCallback,
                                       private ILocalizer
{
public:
  CGUIDialogSubtitleStream();
  ~CGUIDialogSubtitleStream() override;
  bool OnMessage(CGUIMessage& message) override;
  void FrameMove() override;

protected:
  void OnInitWindow() override;
  void OnDeinitWindow(int nextWindowID) override;
  void OnWindowUnload() override;

private:
  std::string Localize(std::uint32_t code) const override;
  void CreateBrightnessControls();
  void ClearBrightnessControls();
  void RefreshBrightnessControls();
  std::unique_ptr<CGUIControlBaseSetting> BindSetting(const std::shared_ptr<CSetting>& setting,
                                                      int id);
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;
  void OnSettingPropertyChanged(const std::shared_ptr<const CSetting>& setting,
                                const char* propertyName) override;

  std::vector<CGUIControl*> m_rows;
  std::map<int, std::unique_ptr<CGUIControlBaseSetting>> m_bindings;
  std::atomic<bool> m_refreshPending{false};
  bool m_savePending{false};
};
