/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of CoreELEC - https://coreelec.org
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DtbXml.h"

#include "filesystem/File.h"
#include "utils/XBMCTinyXML2.h"
#include "utils/log.h"

#include <cstdlib>
#include <mutex>

#include <sys/wait.h>

namespace
{
constexpr const char* DTBXML_FILE = "/flash/dtb.xml";
constexpr const char* DTBXML_TOOL = "/usr/lib/coreelec/dtb-xml";
constexpr const char* STATUS_CUSTOM = "custom";
constexpr const char* STATUS_DEFAULT = "default";

tinyxml2::XMLElement* FindCustomValue(CXBMCTinyXML2& doc, const std::string& node)
{
  auto* root = doc.RootElement();
  if (!root)
    return nullptr;

  auto* option = root->FirstChildElement(node.c_str());
  if (!option)
    return nullptr;

  for (auto* child = option->FirstChildElement(); child; child = child->NextSiblingElement())
  {
    const char* name = child->Attribute("name");
    if (!name || std::string(name) != STATUS_CUSTOM)
      continue;

    auto* cmd = child->FirstChildElement("cmd");
    return cmd ? cmd->FirstChildElement("value") : nullptr;
  }

  return nullptr;
}
} // namespace

std::string DTBXML::SafeValue(const std::string& value)
{
  // dtb-xml passes values unquoted through eval and xmlstarlet unesc
  std::string safeValue;
  for (const char c : value)
  {
    if (c < ' ' || c > '~' || std::string("\"$`\\&<>'").find(c) != std::string::npos)
      continue;

    if (c == ' ' && (safeValue.empty() || safeValue.back() == ' '))
      continue;

    safeValue += c;
  }

  if (!safeValue.empty() && safeValue.back() == ' ')
    safeValue.pop_back();

  return safeValue;
}

std::string DTBXML::GetCustomValue(const std::string& node)
{
  CXBMCTinyXML2 doc;
  if (!XFILE::CFile::Exists(DTBXML_FILE) || !doc.LoadFile(DTBXML_FILE) || !doc.RootElement())
    return "";

  const auto* option = doc.RootElement()->FirstChildElement(node.c_str());
  const char* status = option ? option->Attribute("status") : nullptr;
  if (!status || std::string(status) != STATUS_CUSTOM)
    return "";

  const auto* value = FindCustomValue(doc, node);
  return value && value->GetText() ? value->GetText() : "";
}

bool DTBXML::SetCustomValue(const std::string& node, const std::string& value)
{
  static std::mutex writeMutex;
  std::unique_lock lock(writeMutex);

  if (!XFILE::CFile::Exists(DTBXML_TOOL))
    return false;

  const std::string safeValue = SafeValue(value);

  CXBMCTinyXML2 doc;
  auto* xmlValue = doc.LoadFile(DTBXML_FILE) ? FindCustomValue(doc, node) : nullptr;
  if (!xmlValue)
  {
    CLog::Log(LOGERROR, "DTBXML::SetCustomValue: option '{}' not found in {}", node, DTBXML_FILE);
    return false;
  }

  doc.RootElement()
      ->FirstChildElement(node.c_str())
      ->SetAttribute("status", safeValue.empty() ? STATUS_DEFAULT : STATUS_CUSTOM);
  xmlValue->SetText(safeValue.c_str());

  const bool readOnly = system("grep -q ' /flash vfat ro,' /proc/mounts") == 0;
  if (readOnly)
    system("mount -o remount,rw /flash");

  const bool saved = doc.SaveFile(DTBXML_FILE);
  system("sync");
  if (readOnly)
    system("mount -o remount,ro /flash");

  if (!saved)
  {
    CLog::Log(LOGERROR, "DTBXML::SetCustomValue: failed to write {}", DTBXML_FILE);
    return false;
  }

  // dtb-xml exits with 1 when it changed dtb.img
  const int ret = system(DTBXML_TOOL);
  if (ret < 0 || WEXITSTATUS(ret) > 1)
    CLog::Log(LOGERROR, "DTBXML::SetCustomValue: {} failed with {}", DTBXML_TOOL, ret);

  return true;
}
