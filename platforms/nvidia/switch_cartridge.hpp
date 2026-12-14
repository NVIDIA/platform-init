// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

#pragma once

#include <string>
#include <string_view>

namespace nvidia
{

inline constexpr std::string_view cartridge_config_path =
    "/etc/hw-mgmt-bmc-copy-cartridge-data.json";

// Created once the CPLD holds the cartridge data;
// switch-cartridge-sync.service only runs while it is absent.
inline constexpr std::string_view cartridge_synced_marker =
    "/run/cartridge-cpld-synced";

// Copies the primary cable cartridge FRU's rack, topology, tray and slot ids
// into the switch-board CPLD, as configured by the JSON at path. Only while
// the BMC owns the I2C tree (host CPU off).
void copy_cartridge_data(const std::string& path);

// switch-cartridge-sync: a single copy attempt, done only while the host CPU
// is off. A non-zero return asks systemd to retry.
int cartridge_sync(const std::string& path);

} // namespace nvidia
