/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of CoreELEC - https://coreelec.org
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <string>

// access to a free text option of the CoreELEC /flash/dtb.xml, applied to dtb.img by dtb-xml
namespace DTBXML
{
// `value` reduced to the characters dtb-xml passes safely through the shell and xmlstarlet
std::string SafeValue(const std::string& value);

// the value of option `node` when its status is `custom`, otherwise empty
std::string GetCustomValue(const std::string& node);

// store `value` as `custom` status of option `node`, an empty `value` returns the option to its
// `default` status, then dtb-xml applies dtb.xml to dtb.img
bool SetCustomValue(const std::string& node, const std::string& value);
} // namespace DTBXML
