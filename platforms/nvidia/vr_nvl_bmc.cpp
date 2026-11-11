// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 NVIDIA

// Platform init for vr-nvl-bmc, and for vr-nvl-bmc-vhmc, where a vHMC
// container replaces the HMC.

#include "compute_bmc_common.hpp"
#include "utilities.hpp"
#include "vr_pdb.hpp"

#include <array>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nvidia
{

static void apply_ncsi_hsc_gpio_from_networkd()
{
    static constexpr auto cfg = "/etc/systemd/network/00-bmc-ncsi0.network";
    static constexpr auto line = "HSC4_S5_OR_S0_N-O";

    std::ifstream f{cfg};
    if (!f)
    {
        std::cerr << std::format("vr-nvl-bmc: NCSI: no {}\n", cfg);
        return;
    }
    if (!gpiod::find_line(line))
    {
        std::cerr << std::format("vr-nvl-bmc: NCSI: {} not available\n", line);
        return;
    }

    static constexpr std::string_view ws = " \t\r\v\f";
    std::string policy;
    for (std::string l; policy.empty() && std::getline(f, l);)
    {
        std::string_view v{l};
        v.remove_prefix(std::min(v.find_first_not_of(ws), v.size()));
        if (!v.starts_with("ActivationPolicy"))
            continue;
        v.remove_prefix(std::string_view{"ActivationPolicy"}.size());
        v.remove_prefix(std::min(v.find_first_not_of(ws), v.size()));
        if (!v.starts_with('='))
            continue;
        v.remove_prefix(1);
        v.remove_prefix(std::min(v.find_first_not_of(ws), v.size()));
        policy = v.substr(0, v.find_first_of(" \t\r\v\f#;"));
    }
    std::ranges::transform(policy, policy.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    if (policy == "down" || policy == "always-down" || policy == "manual")
        gpio::set(line, 0);
    else if (policy == "up" || policy == "always-up" || policy == "bound")
        gpio::set(line, 1);
    else
        std::cerr << std::format(
            "vr-nvl-bmc: NCSI: ActivationPolicy '{}'; leaving {} unchanged\n",
            policy, line);
}

// The HPM boards, present while their IOX at 0x20 is bound.
static constexpr std::array<compute::BoardLine, 2> hpm_standby_pg{{
    {"B0_M0", 2, 0x20, "B0_M0_STBY_POWER_PG-I"},
    {"B1_M0", 7, 0x20, "B1_M0_STBY_POWER_PG-I"},
}};

static constexpr std::array<compute::BoardLine, 2> hpm_mcu_ok{{
    {"B0_M0", 2, 0x20, "B0_M0_HPM_MCU_OK-I"},
    {"B1_M0", 7, 0x20, "B1_M0_HPM_MCU_OK-I"},
}};

static constexpr std::array<compute::BoardLine, 2> hpm_cpld_ready{{
    {"B0_M0", 2, 0x20, "B0_M0_CPLD_READY-I"},
    {"B1_M0", 7, 0x20, "B1_M0_CPLD_READY-I"},
}};

// rtc-detection.sh's buses.
static constexpr std::array<unsigned, 2> rtc_buses{{5, 19}};
// The RTC parts the BMC module may carry, at 0x6f.
static constexpr std::array<RtcId, 2> rtc_parts{{
    {0x6f, 0x10, 0x5c, "nct3018y"},
    {0x6f, 0x10, 0x4e, "pcf85053a"},
}};
static constexpr compute::Rtc rtc{rtc_buses, rtc_parts};

// How BMC_HMC_MUX_SEL-O routes I2C_MGMT1 and the GPU-side USB.
enum class HmcMux
{
    // By HMC_PRSNT_R-I: a fitted HMC gets the dedicated path.
    Detect,
    // Always the BMC bypass: the vHMC container replaces the HMC.
    ForceBypass,
};

// The vHMC needs MGMT1 and the GPU-side USB whatever HMC_PRSNT_R-I reads,
// including on a board with an HMC fitted.
static void force_hmc_bypass(std::string_view tag)
{
    const int present = gpio_get("HMC_PRSNT_R-I");
    std::cerr << std::format("{}: vHMC: forcing BMC_HMC_MUX_SEL-O low (bypass) "
                             "whatever HMC_PRSNT_R-I reads (read {})\n",
                             tag, present);
    gpio::set("BMC_HMC_MUX_SEL-O", 0);
}

// The I2C_MGMT1 expanders that the vHMC device tree declares: 0x20 and 0x21
// on bus 1 (board 0) and on bus 3 (board 1).
static constexpr std::array<unsigned, 2> mgmt1_buses{{1, 3}};
static constexpr std::array<unsigned, 2> mgmt1_iox{{0x20, 0x21}};
static constexpr size_t mgmt1_bind_attempts = 10;

struct Mgmt1Iox
{
    unsigned bus;
    unsigned addr;
    int err = 0;
};

static bool mgmt1_try_bind(std::string_view tag, Mgmt1Iox& iox, size_t attempt)
{
    const auto dev = std::format("{}-{:04x}", iox.bus, iox.addr);
    if (iox_present(iox.bus, iox.addr))
    {
        std::cerr << std::format("{}: MGMT1: {} bound\n", tag, dev);
        return true;
    }
    if (!std::filesystem::exists("/sys/bus/i2c/devices/" + dev))
        return false;
    iox.err = detail::sysfs_write("/sys/bus/i2c/drivers/pca953x/bind", dev);
    if (!iox_present(iox.bus, iox.addr))
        return false;
    std::cerr << std::format("{}: MGMT1: bound {} (attempt {})\n", tag, dev,
                             attempt);
    return true;
}

// The MGMT1 expanders' probe fails while the mux selects the HMC or before
// standby power is up, so they are bound once both are done, as
// vhmc-mgmt1-setup.sh did. Board 1 is optional (an L6 has a single HPM module)
// and counts as fitted while its HPM IOX is bound. Each pass retries every
// expander still unbound, 1s apart; one left unbound is logged and does not
// fail the init.
static void bind_mgmt1_expanders(std::string_view tag)
{
    std::vector<Mgmt1Iox> pending;
    for (size_t board = 0; board < mgmt1_buses.size(); ++board)
    {
        const auto& hpm = hpm_standby_pg[board];
        if (board > 0 && !iox_present(hpm.bus, hpm.iox))
        {
            std::cerr << std::format(
                "{}: MGMT1: board {} not fitted ({}-{:04x} unbound); "
                "skipping bus {}\n",
                tag, board, hpm.bus, hpm.iox, mgmt1_buses[board]);
            continue;
        }
        for (unsigned addr : mgmt1_iox)
            pending.push_back(Mgmt1Iox{mgmt1_buses[board], addr, 0});
    }

    for (size_t attempt = 1;; ++attempt)
    {
        std::erase_if(pending, [&](Mgmt1Iox& iox) {
            return mgmt1_try_bind(tag, iox, attempt);
        });
        if (pending.empty() || attempt >= mgmt1_bind_attempts)
            break;
        std::this_thread::sleep_for(std::chrono::seconds{1});
    }

    for (const auto& iox : pending)
    {
        const auto dev = std::format("{}-{:04x}", iox.bus, iox.addr);
        if (!std::filesystem::exists("/sys/bus/i2c/devices/" + dev))
            std::cerr << std::format(
                "{}: MGMT1: ERROR: {} not present, check the device tree\n",
                tag, dev);
        else
            std::cerr << std::format(
                "{}: MGMT1: ERROR: failed to bind {} after {} attempts{}; "
                "the vHMC lacks its GPIOs\n",
                tag, dev, mgmt1_bind_attempts,
                iox.err != 0 ? ": " + std::system_category().message(iox.err)
                             : std::string{});
    }
}

static int init_vr_nvl_bmc_common(std::string_view tag, HmcMux mux)
{
    std::cerr << std::format("{}: platform init start\n", tag);

    compute::create_state_dir();

    if (compute::bmc_cold_boot("B0_M0_STBY_POWER_PG-I"))
    {
        gpio::set("GLOBAL_WP-O", 0);
        mask_pdb_hsc_faults(9);
        configure_pdb_tmp_alert_threshold(9);
        gpio::set("BF3_AOC_NCSI_PRSNT_L-I", 0);
        gpio::set("MUX_I2C_ESPI_SEL-O", 0);
        gpio::set("1GB_NIC_ENABLE-O", 1);
    }

    compute::bind_expanders(9, {0x20, 0x75});

    apply_ncsi_hsc_gpio_from_networkd();

    compute::enable_pdb_standby_power(tag, 9);
    if (!compute::wait_bmc_standby_power(tag, compute::PgSource::Gpio,
                                         "STBY_POWER_PG-I", "STBY_POWER_PG-I"))
        return compute::init_failed(rtc);

    gpio::set("HMC_RST_R_L-O", 1);

    if (!compute::wait_pdb_standby_power(tag, 9, compute::PgSource::Gpio))
        return compute::init_failed(rtc);

    if (mux == HmcMux::ForceBypass)
        force_hmc_bypass(tag);
    else
        hmc_mux_select("HMC_PRSNT_R-I", "BMC_HMC_MUX_SEL-O");

    compute::bind_expanders(1, {0x20, 0x21});
    compute::bind_expanders(2, {0x20, 0x21, 0x22, 0x23, 0x24});
    compute::bind_expanders(7, {0x20, 0x21, 0x22, 0x23, 0x24});

    // Unused SOCAMM select pins: drive them low instead of floating.
    for (auto [bus, board] : {std::pair{2, "B0"}, std::pair{7, "B1"}})
    {
        if (!std::filesystem::exists(
                std::format("/sys/bus/i2c/drivers/pca953x/{}-0021", bus)))
            continue;
        for (const auto* pin :
             {"M0_C0_SOCAMM_DAC_SEL0-O", "M0_C1_SOCAMM_DAC_SEL1-O",
              "M0_C1_SOCAMM_I2C_SEL_R-O"})
            gpio::set(std::format("{}_{}", board, pin).c_str(), 0);
    }

    gpio::set("USB_MUX_EN-O", 1);
    gpio::set("BMC_MUX_PI3DP_SEL-O", 0);

    const bool boards_ready =
        compute::wait_boards_standby_power(tag, hpm_standby_pg,
                                           compute::PgSource::Gpio) &&
        compute::wait_boards_ready(tag, hpm_mcu_ok, "HPM_MCU_OK") &&
        compute::wait_boards_ready(tag, hpm_cpld_ready, "CPLD_READY");
    // Before READY=1, which Entity Manager and the vHMC start after; also
    // when a board wait failed, since the vHMC still starts.
    if (mux == HmcMux::ForceBypass)
        bind_mgmt1_expanders(tag);
    if (!boards_ready)
        return compute::init_failed(rtc);

    // USB recovery is best effort and must not block BMC startup.
    if (!compute::reset_usb_hub_if_absent(tag, "B0_M0_USB_HUB0_RST_L-O",
                                          "/dev/ttyUSB0"))
        std::cerr << tag << ": USB_HUB0 reset failed on board 0; continuing\n";
    if (!compute::reset_usb_hub_if_absent(tag, "B1_M0_USB_HUB0_RST_L-O",
                                          "/dev/ttyUSB4"))
        std::cerr << tag << ": USB_HUB0 reset failed on board 1; continuing\n";

    if (!compute::check_rofs_and_mtd(tag))
        return compute::init_failed(rtc);

    // Before READY: FruDevice and EntityManager start after it.
    select_pdb_profile(9);

    return compute::bmc_ready(tag, rtc);
}

int init_vr_nvl_bmc()
{
    return init_vr_nvl_bmc_common("vr-nvl-bmc", HmcMux::Detect);
}

// The HMC is still released from reset; only the mux and MGMT1 differ.
int init_vr_nvl_bmc_vhmc()
{
    return init_vr_nvl_bmc_common("vr-nvl-bmc-vhmc", HmcMux::ForceBypass);
}

} // namespace nvidia
