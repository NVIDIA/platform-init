// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

#include "nvidia/switch_cartridge.hpp"

#include <string>

int main(int argc, char** argv)
{
    return nvidia::cartridge_sync(
        argc > 1 ? argv[1] : std::string{nvidia::cartridge_config_path});
}
