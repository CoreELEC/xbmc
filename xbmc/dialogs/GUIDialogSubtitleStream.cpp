/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "GUIDialogSubtitleStream.h"

#include "ServiceBroker.h"
#include "dialogs/GUIDialogNumeric.h"
#include "guilib/GUIControlGroupList.h"
#include "guilib/GUIMessage.h"
#include "input/actions/ActionIDs.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingSection.h"
#include "settings/windows/GUIControlSettings.h"
#include "utils/Variant.h"
#include "utils/log.h"
#include "video/dialogs/SubtitleBrightnessSettings.h"

namespace
{
constexpr int SETTINGS_LIST = 9100;
constexpr int TOGGLE_TEMPLATE = 9110;
constexpr int SPINNER_TEMPLATE = 9111;
constexpr int SLIDER_TEMPLATE = 9112;
constexpr int EDIT_TEMPLATE = 9113;
constexpr int TITLE_TEMPLATE = 9114;
constexpr int FIRST_DYNAMIC_CONTROL = 9200;
constexpr int CANCEL_BUTTON = 7;
constexpr auto HAS_SETTINGS = "SubtitleHDRControls";

class CSubtitleChooserNumericEdit final : public CGUIEditControl
{
public:
  explicit CSubtitleChooserNumericEdit(const CGUIEditControl& prototype)
    : CGUIEditControl(prototype)
  {
  }

  void OnClick() override
  {
    // A skin reload or closing the chooser can destroy this row while the
    // nested keypad is open. A rebuilt row may have the same ID and address.
    const std::weak_ptr<Lifetime> origin = m_lifetime;
    std::string number = GetLabel2();
    const std::string heading = m_inputHeading;
    if (!CGUIDialogNumeric::ShowAndGetNumber(number, heading) || origin.expired())
      return;

    SetLabel2(number);
    CGUIMessage changed(GUI_MSG_CLICKED, GetID(), GetParentID());
    SendWindowMessage(changed);
  }

private:
  struct Lifetime
  {
  };
  const std::shared_ptr<Lifetime> m_lifetime = std::make_shared<Lifetime>();
};

template<typename Control>
Control* CloneControl(CGUIControl* prototype)
{
  auto* typed = dynamic_cast<Control*>(prototype);
  return typed ? typed->Clone() : nullptr;
}

void AppendRow(CGUIControlGroupList& list, CGUIControl& control, int id)
{
  control.SetID(id);
  control.SetWidth(list.GetWidth());
  control.SetVisible(true);
  control.AllocResources();
  list.AddControl(&control);
}
} // unnamed namespace

CGUIDialogSubtitleStream::CGUIDialogSubtitleStream()
  : CGUIDialogSelect(WINDOW_DIALOG_SELECT_SUBTITLE_STREAM)
{
}

CGUIDialogSubtitleStream::~CGUIDialogSubtitleStream() = default;

std::string CGUIDialogSubtitleStream::Localize(std::uint32_t code) const
{
  return CServiceBroker::GetResourcesComponent().GetLocalizeStrings().Get(code);
}

std::unique_ptr<CGUIControlBaseSetting> CGUIDialogSubtitleStream::BindSetting(
    const std::shared_ptr<CSetting>& setting, int id)
{
  const auto& type = setting->GetControl()->GetType();
  const std::string text = Localize(setting->GetLabel());
  if (type == "toggle")
  {
    if (auto* control = CloneControl<CGUIRadioButtonControl>(GetControl(TOGGLE_TEMPLATE)))
    {
      control->SetLabel(text);
      return std::make_unique<CGUIControlRadioButtonSetting>(control, id, setting,
                                                             static_cast<ILocalizer*>(this));
    }
  }
  else if (type == "spinner")
  {
    if (auto* control = CloneControl<CGUISpinControlEx>(GetControl(SPINNER_TEMPLATE)))
    {
      control->SetText(text);
      return std::make_unique<CGUIControlSpinExSetting>(control, id, setting,
                                                        static_cast<ILocalizer*>(this));
    }
  }
  else if (type == "slider")
  {
    if (auto* control = CloneControl<CGUISettingsSliderControl>(GetControl(SLIDER_TEMPLATE)))
    {
      control->SetText(text);
      return std::make_unique<CGUIControlSliderSetting>(control, id, setting,
                                                        static_cast<ILocalizer*>(this));
    }
  }
  else if (type == "edit")
  {
    if (const auto* prototype = dynamic_cast<CGUIEditControl*>(GetControl(EDIT_TEMPLATE)))
    {
      auto* control = new CSubtitleChooserNumericEdit(*prototype);
      control->SetLabel(text);
      return std::make_unique<CGUIControlEditSetting>(control, id, setting,
                                                      static_cast<ILocalizer*>(this));
    }
  }
  return {};
}

void CGUIDialogSubtitleStream::CreateBrightnessControls()
{
  auto* list = dynamic_cast<CGUIControlGroupList*>(GetControl(SETTINGS_LIST));
  if (!list || !GetControl(TOGGLE_TEMPLATE) || !GetControl(SPINNER_TEMPLATE) ||
      !GetControl(SLIDER_TEMPLATE) || !GetControl(EDIT_TEMPLATE) || !GetControl(TITLE_TEMPLATE))
    return;

  const auto level = KODI::VIDEO::SUBTITLES::GetBrightnessSettingLevel();
  SettingsContainer watched;
  int id = FIRST_DYNAMIC_CONTROL;
  for (const auto& group : KODI::VIDEO::SUBTITLES::GetBrightnessSettingsGroups(level))
  {
    if (auto* title = CloneControl<CGUILabelControl>(GetControl(TITLE_TEMPLATE)))
    {
      title->SetLabel(Localize(group->GetLabel()));
      AppendRow(*list, *title, id++);
      m_rows.push_back(title);
    }
    for (const auto& setting : group->GetSettings(level))
    {
      auto binding = BindSetting(setting, id);
      if (!binding)
        continue;
      AppendRow(*list, *binding->GetControl(), id);
      m_rows.push_back(binding->GetControl());
      watched.insert(setting->GetId());
      m_bindings.emplace(id++, std::move(binding));
    }
  }
  if (!watched.empty())
  {
    CServiceBroker::GetSettingsComponent()->GetSettings()->RegisterCallback(this, watched);
    SetProperty(HAS_SETTINGS, "true");
    RefreshBrightnessControls();
  }
}

void CGUIDialogSubtitleStream::ClearBrightnessControls()
{
  if (m_rows.empty())
    return;
  if (!m_bindings.empty())
    CServiceBroker::GetSettingsComponent()->GetSettings()->UnregisterCallback(this);
  m_bindings.clear();
  if (auto* list = dynamic_cast<CGUIControlGroupList*>(GetControl(SETTINGS_LIST)))
  {
    for (auto* row : m_rows)
    {
      if (list->RemoveControl(row))
        delete row;
    }
  }
  m_rows.clear();
  m_refreshPending = false;
  SetProperty(HAS_SETTINGS, "");
}

void CGUIDialogSubtitleStream::OnInitWindow()
{
  CreateBrightnessControls();
  CGUIDialogSelect::OnInitWindow();
}

void CGUIDialogSubtitleStream::OnDeinitWindow(int nextWindowID)
{
  CGUIDialogSelect::OnDeinitWindow(nextWindowID);
  if (m_savePending)
  {
    if (!CServiceBroker::GetSettingsComponent()->GetSettings()->Save())
      CLog::LogF(LOGERROR, "Could not save subtitle brightness settings");
    m_savePending = false;
  }
  ClearBrightnessControls();
}

void CGUIDialogSubtitleStream::OnWindowUnload()
{
  ClearBrightnessControls();
  CGUIDialogSelect::OnWindowUnload();
}

bool CGUIDialogSubtitleStream::OnMessage(CGUIMessage& message)
{
  if (!m_bindings.empty() && message.GetMessage() == GUI_MSG_CLICKED)
  {
    const int sender = message.GetSenderId();
    auto it = m_bindings.find(sender);
    if (it != m_bindings.end())
    {
      auto& binding = it->second;
      const auto& setting = binding->GetSetting();
      if (setting->IsVisible() && setting->IsEnabled())
      {
        const auto previous = setting->ToString();
        if (binding->OnClick() && setting->ToString() != previous)
          m_savePending = true;
        m_refreshPending = true;
      }
      // Settings clicks must never confirm the highlighted stream.
      return true;
    }
    if (sender == CANCEL_BUTTON)
      return OnBack(ACTION_NAV_BACK);
    // Only the native stream list can confirm a track. In particular, clicks
    // from the settings pane, its scrollbar or a group title are not track clicks.
    if (!m_viewControl.HasControl(sender))
      return CGUIDialogBoxBase::OnMessage(message);
  }
  return CGUIDialogSelect::OnMessage(message);
}

void CGUIDialogSubtitleStream::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  m_refreshPending = true;
}

void CGUIDialogSubtitleStream::OnSettingPropertyChanged(
    const std::shared_ptr<const CSetting>& setting, const char* propertyName)
{
  m_refreshPending = true;
}

void CGUIDialogSubtitleStream::RefreshBrightnessControls()
{
  for (const auto& entry : m_bindings)
    entry.second->UpdateFromSetting();

  const auto focused = m_bindings.find(GetFocusedControlID());
  if (focused != m_bindings.end() && !focused->second->GetControl()->CanFocus())
    SET_CONTROL_FOCUS(SETTINGS_LIST, 0);
}

void CGUIDialogSubtitleStream::FrameMove()
{
  if (m_refreshPending.exchange(false))
    RefreshBrightnessControls();
  CGUIDialogSelect::FrameMove();
}
