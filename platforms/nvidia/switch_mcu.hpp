// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

// Switch BMC MCU reset, driven by mcu-devices.json (hw-management-mcu.sh).

#pragma once

#include "switch_common.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nvidia
{

struct McuLines
{
    std::string name;
    std::string reset;
    std::string ready;
    // Optional: an attribute under the hw-management system directory that
    // tells whether the board carrying the MCU is installed, and the value
    // it reads then. A ready line from an empty slot can read as ready.
    std::string present_attr;
    std::optional<std::string> present_value;
};

struct McuConfig
{
    // Reset and recovery are active-high instead of idle-complement.
    bool pulse_high_low = false;
    std::vector<McuLines> mcus;
};

namespace detail
{

McuConfig parse_mcu_config(std::string_view text);

// A trailing "_L" means ready is asserted low.
char mcu_ready_level(std::string_view ready_name);

} // namespace detail

// Pulse every MCU's reset, then wait up to 10 s each for ready. A missing
// config is a no-op. An MCU whose present_attr reads other than its
// present_value is skipped; an unreadable attribute counts as present.
void hw_mgmt_mcu_reset(std::string_view config = "/etc/mcu-devices.json",
                       std::string_view gpio_dir = hw_mgmt_system_path);

} // namespace nvidia
