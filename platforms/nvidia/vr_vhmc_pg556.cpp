// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

// Platform init for the vr-nvl-vhmc-pg556 virtual HMC, a systemd-nspawn guest
// of the PG556 BMC. As on the vr-quark virtual HMC it takes the HPM MCU out of
// reset and brings up the MCTP links, but PG556 has no HMC card: the guest
// stands in for an embedded SMM.
//
// Link names and GPIO line names are those of the PG556 BMC: the USB links are
// named after the USB positions on bus 2 (musb2_1_<port>) and the MGMT1 buses
// are I2C10 and I2C12 (host boards 0 and 1). Anything marked TODO(pg556) is
// still a mock-up from the Strata tray.

#include "compute_hmc_common.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <string_view>

namespace nvidia
{

struct Pg556MctpLink
{
    std::string_view name;
    unsigned eid;
};

// The links the BMC hands to the container at start, with this HMC's EID on
// each. USB bus 2 has one hub for both host boards: ports 1 and 3 are the
// GPU-side MCUs of host board 0 and 1, ports 2 and 4 the USB device ports of
// the two host CPUs. The BMC sets up the links it moves in later itself.
// TODO(pg556): the EIDs are the Strata values; confirm them (the EIDs of the
// BMC-side checks, 10/20 GPU MCU, 13/23 HPM MCU, 14/24 CPU RoT, are those of
// the remote endpoints, not of this HMC).
static constexpr std::array<Pg556MctpLink, 6> mctp_links{{
    {"musb2_1_1", 8},   // GPU-MCU USB, host board 0
    {"musb2_1_2", 8},   // CPU USB
    {"musb2_1_3", 8},   // GPU-MCU USB, host board 1
    {"musb2_1_4", 8},   // CPU USB
    {"mctpi2c10", 200}, // MGMT1, host board 0
    {"mctpi2c12", 200}, // MGMT1, host board 1
}};

static bool run(std::string_view tag, const std::string& cmd)
{
    const int rc = std::system(cmd.c_str()); // NOLINT(cert-env33-c)
    if (rc != 0)
    {
        std::cerr << std::format("{}: '{}' failed (status {})\n", tag, cmd, rc);
    }
    return rc == 0;
}

static bool setup_mctp_links(std::string_view tag)
{
    bool ok = true;
    for (const auto& [name, eid] : mctp_links)
    {
        if (!std::filesystem::exists(std::format("/sys/class/net/{}", name)))
        {
            std::cerr << std::format("{}: MCTP link {} not present\n", tag,
                                     name);
            continue;
        }
        if (!run(tag, std::format("/usr/bin/mctp link set {} up", name)) ||
            !run(tag,
                 std::format("/usr/bin/mctp addr add {} dev {}", eid, name)))
        {
            ok = false;
        }
    }
    return ok;
}

// The HMC to HPM MCU I2C enable line of each host board.
static constexpr std::array<const char*, 2> mcu_enable_lines{
    "BRD0_HMC_TO_MCU_I2C_EN-O", "BRD1_HMC_TO_MCU_I2C_EN-O"};

int init_vr_vhmc_pg556()
{
    constexpr std::string_view tag = "vr-vhmc-pg556";
    compute::release_hpm_mcu_reset(tag, mcu_enable_lines);
    if (!setup_mctp_links(tag))
    {
        std::cerr << std::format("{}: MCTP link setup failed\n", tag);
        return EXIT_FAILURE;
    }
    return notify_ready_and_wait();
}

} // namespace nvidia
