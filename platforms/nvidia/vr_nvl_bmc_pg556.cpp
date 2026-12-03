// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

// Platform init for vr-nvl-bmc-pg556, the PG556 compute blade (AST2700). It
// follows vr_nvl_bmc_ast2700.cpp with these differences:
//  - the 12V inputs come from two PDBs that the BMC reaches through USB
//    CP2112 bridges, not I2C; there is no 48V input, hot-swap controller or
//    HMC-present strap to manage, and the PDB main-power enables belong to
//    the power-control daemon;
//  - a GreenPAK watchdog replaces the PDB-driven one, on I2C0, which nothing
//    may touch;
//  - the adapter MCUs are reset and recovered through the system IO
//    expanders on I2C14 (no CP2112);
//  - BMC_READY (GPIOE1) is raised here at the end of init and lowered again
//    when the daemon gets SIGTERM or SIGINT (BMC shutdown; the daemon stays
//    alive after READY=1, so systemd stops it that way), see
//    compute::lower_bmc_ready_on_term. The receiver and the polarity of the
//    signal are not confirmed on hardware.
// The strata-lf variant (Strata hardware with an AST2700 BMC) runs the
// vr-nvl-bmc-ast2700 init instead, see platform.cpp.
//
// Bus numbers and GPIO line names are those of the PG556 kernel device tree
// (aspeed-bmc-nvidia-vr-nvl-bmc-pg556.dts). Anything still marked TODO(pg556)
// is not in that tree.

#include "compute_bmc_common.hpp"
#include "utilities.hpp"

#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace nvidia
{

using namespace std::chrono_literals;

static constexpr auto tag = "vr-nvl-bmc-pg556";

// I2C0 is the bus of the GreenPAK watchdog (U1820), which can switch the
// standby rails off. The device tree leaves it disabled: nothing here may
// bind or probe a device on it. The PDBs are on USB (CP2112 bridges, I2C
// adapters 84 and 85, lines PDBn_MAIN_PWR_OK-I and so on), not on any I2C bus
// of the BMC.

// The HPM IO expanders: MGMT0 of host board 0 (I2C11) and 1 (I2C8).
static constexpr unsigned hpm_b0_bus = 11;
static constexpr unsigned hpm_b1_bus = 8;
// MGMT1 of host board 0 (I2C10) and 1 (I2C12), kept for the vHMC container.
static constexpr unsigned mgmt1_b0_bus = 10;
static constexpr unsigned mgmt1_b1_bus = 12;
// The two system IO expanders (adapter MCU reset and recovery, LEDs, ...).
static constexpr unsigned system_iox_bus = 14;

// The HPM boards, present while their IOX at 0x20 is bound.
static constexpr std::array<compute::BoardLine, 2> hpm_standby_pg{{
    {"B0_M0", hpm_b0_bus, 0x20, "B0_M0_STBY_POWER_PG-I"},
    {"B1_M0", hpm_b1_bus, 0x20, "B1_M0_STBY_POWER_PG-I"},
}};

static constexpr std::array<compute::BoardLine, 2> hpm_mcu_ok{{
    {"B0_M0", hpm_b0_bus, 0x20, "B0_M0_HPM_MCU_OK-I"},
    {"B1_M0", hpm_b1_bus, 0x20, "B1_M0_HPM_MCU_OK-I"},
}};

static constexpr std::array<compute::BoardLine, 2> hpm_cpld_ready{{
    {"B0_M0", hpm_b0_bus, 0x20, "B0_M0_CPLD_READY-I"},
    {"B1_M0", hpm_b1_bus, 0x20, "B1_M0_CPLD_READY-I"},
}};

// The RTC is on I2C14.
static constexpr std::array<unsigned, 1> rtc_buses{{14}};
// The RTC parts of the family, at 0x6f.
static constexpr std::array<RtcId, 2> rtc_parts{{
    {0x6f, 0x10, 0x5c, "nct3018y"},
    {0x6f, 0x10, 0x4e, "pcf85053a"},
}};
static constexpr compute::Rtc rtc{rtc_buses, rtc_parts};

// An adapter MCU, held in reset and recovery by an IO expander pin pair.
struct AdapterMcu
{
    const char* rst_l;
    const char* recovery_l;
};

// The MCUs of the network adapters, on the two system IO expanders of I2C14
// (U73 at 0x20, U1676 at 0x21). The first four are those of the E/W adapter
// groups, one per group of two CX9 adapters (IO board n of the device tree):
// 0x20 holds groups 0 and 2, 0x21 groups 1 and 3. The fifth is the MCU of the
// N/S adapter (USB 1-1.4, I2C bus 77), on lines 0 and 1 of 0x21, which the
// device tree names as the fifth pair.
static constexpr std::array<AdapterMcu, 5> adapter_mcus{{
    {"IOB0_MCU_RST_L-O", "IOB0_MCU_RECOVERY_L-O"},
    {"IOB1_MCU_RST_L-O", "IOB1_MCU_RECOVERY_L-O"},
    {"IOB2_MCU_RST_L-O", "IOB2_MCU_RECOVERY_L-O"},
    {"IOB3_MCU_RST_L-O", "IOB3_MCU_RECOVERY_L-O"},
    {"IOB4_MCU_RST_L-O", "IOB4_MCU_RECOVERY_L-O"},
}};

// The state the CP2112 held across a BMC reset is gone: take every adapter
// MCU out of recovery and reset, in the idle state the Strata CP2112 left
// them. A pin on an expander that is not bound is only logged by gpio::set.
static void release_adapter_mcus()
{
    for (const auto& mcu : adapter_mcus)
    {
        gpio::set(mcu.recovery_l, 1);
        gpio::set(mcu.rst_l, 1);
    }
}

// The GreenPAK (U1820) output WATCHDOG_TRIGGERED_FLAG_N is inverted by an
// NFET before it reaches the SoC (ball AB25, device tree line
// WATCHDOG_TRIGGERED_FLAG-I), so the line reads high after the GreenPAK cut
// power.
// TODO(pg556): confirm the polarity on hardware; the schematic shows the
// NFET, the change list only names the active-low signal.
static void log_watchdog_cause()
{
    const int flag = gpio_get("WATCHDOG_TRIGGERED_FLAG-I");
    if (flag == 1)
        std::cerr << std::format("{}: GreenPAK watchdog triggered the last "
                                 "reset\n",
                                 tag);
    else if (flag < 0)
        std::cerr << std::format("{}: WATCHDOG_TRIGGERED_FLAG-I unreadable\n",
                                 tag);
}

// The GreenPAK is on I2C0 only (its SCL/SDA reach the SoC on G11/H7; the two
// links to I2C4, R15710 and R15711, are not fitted), and I2C0 is disabled in
// the device tree, so no software can program or service the part. Who sends
// the HBLED_N heartbeat is not decided either. Arming BMC_WATCHDOG_EN (SoC
// ball AC25) before a heartbeat source runs would cut the tray's power, so it
// stays off.
// TODO(pg556): arm once the heartbeat owner and the GreenPAK configuration
// (timeout, polarity of BMC_WATCHDOG_EN) are defined.
static constexpr bool arm_watchdog = false;

static void arm_gp_watchdog()
{
    if (!arm_watchdog)
    {
        std::cerr << std::format("{}: GreenPAK watchdog left disabled\n", tag);
        return;
    }
    gpio::set("BMC_WATCHDOG_EN-O", 1);
}

// gpio-leds owns BMC_READY-O (GPIOE1, bmc_ready_noled in the device tree,
// GPIO_TRANSITORY so the level survives the release). Without that node the
// plain GPIO line is driven. The receiver of the signal can remove standby
// power, so it is the last thing the init does before READY=1.
// TODO(pg556): the polarity and receiver (CP2108 GPIO5 / GreenPAK IO8) are
// not confirmed. The line is lowered again on SIGTERM, through the LED node
// only (lower_bmc_ready_on_term).
static constexpr auto bmc_ready_led =
    "/sys/class/leds/bmc_ready_noled/brightness";

static void assert_bmc_ready()
{
    const char* led = bmc_ready_led;
    if (std::filesystem::exists(led))
    {
        if (std::ofstream f{led}; f)
        {
            f << "1\n";
            f.flush();
            if (f)
            {
                return;
            }
        }
        std::cerr << std::format("{}: WARNING: cannot write {}\n", tag, led);
    }
    gpio::set("BMC_READY-O", 1);
}

// The AST2700 EHCI controllers intermittently fail their boot probe
// ("cant setup: -110") and then stay unbound. Rebind the ones the device tree
// enables that are not bound; a bound one is left alone.
static constexpr int ehci_rebind_attempts = 30;
// How long a hub gets to enumerate its ports after its reset line is pulsed.
static constexpr auto usb_hub_reset_wait = 10s;

static void ehci_rebind_unbound()
{
    const std::string drv = "/sys/bus/platform/drivers/ehci-platform";
    // Port C (bus 1), port D (bus 2) and port B (test points only).
    for (const char* dev : {"14121000.usb", "14123000.usb", "12063000.usb"})
    {
        if (!std::filesystem::exists(
                std::format("/sys/bus/platform/devices/{}", dev)))
        {
            std::cerr << std::format("ehci rebind: {} not in the device tree\n",
                                     dev);
            continue;
        }
        const auto bound = std::format("{}/{}", drv, dev);
        if (std::filesystem::exists(bound))
            continue;
        for (int i = 1; i <= ehci_rebind_attempts; ++i)
        {
            detail::sysfs_write(drv + "/bind", dev);
            if (std::filesystem::exists(bound))
            {
                std::cerr << std::format(
                    "ehci rebind: {} bound on attempt {}\n", dev, i);
                break;
            }
            std::this_thread::sleep_for(1s);
        }
        if (!std::filesystem::exists(bound))
            std::cerr << std::format(
                "ehci rebind: {} FAILED after {} attempts\n", dev,
                ehci_rebind_attempts);
    }
}

// A USB hub with a reset line on an IO expander. A reset drops every device
// behind the hub, and two of the hubs are in front of a PDB port: what a PDB
// does when its USB link resets is unknown, and it can switch the 12V input.
struct UsbHub
{
    const char* name;
    const char* controller;
    // Ports of the hub and of its parent hub ("" for a hub at the root).
    const char* ports;
    const char* parent_ports;
    const char* reset_line;
    // A PDB port is behind the hub: reset only while the 12V input is known
    // to be low.
    bool pdb_behind;
};

// Parents come before children. The hub of USB port D (U735, both GPU-side
// MCUs and the CPU USB device ports) is never reset here.
static constexpr std::array<UsbHub, 3> usb_hubs{{
    {"U54", "14121000.usb", "1", "", "USB2_HUB_RST_L-O", true},
    {"U713", "14121000.usb", "1.1", "1", "B0_M0_USB_HUB0_RST_L-O", false},
    {"X_U713", "14121000.usb", "1.2", "1", "B1_M0_USB_HUB0_RST_L-O", true},
}};

// The 12V power-good of the board; the power-control daemon takes the line
// over after this init releases it.
static constexpr auto pg_12v_line = "12V_HSCC_PGOOD-I";

static std::string usb_bus_number(const char* controller)
{
    std::error_code ec;
    std::string bus;
    for (const auto& e : std::filesystem::directory_iterator(
             std::format("/sys/bus/platform/devices/{}", controller), ec))
    {
        const auto name = e.path().filename().string();
        if (name.size() > 3 && name.starts_with("usb") &&
            std::isdigit(static_cast<unsigned char>(name[3])) &&
            (bus.empty() || name.substr(3) < bus))
            bus = name.substr(3);
    }
    return bus;
}

static bool usb_hub_exists(const std::string& bus, const char* ports)
{
    return std::filesystem::exists(
        std::format("/sys/bus/usb/devices/{}-{}", bus, ports));
}

// A parent hub can report its ports once it is authorized and the hub driver
// is bound; the kernel leaves new devices unauthorized and udev opens the
// tree one level at a time. The root hub of the bus is always ready.
static bool usb_parent_ready(const std::string& bus, const char* parent_ports)
{
    if (*parent_ports == '\0')
        return true;
    const auto dev = std::format("{}-{}", bus, parent_ports);
    const auto dir = std::format("/sys/bus/usb/devices/{}", dev);
    if (const auto auth = detail::sysfs_read(dir + "/authorized");
        auth && !auth->starts_with('1'))
        return false;
    return std::filesystem::exists(std::format("{}/{}:1.0/driver", dir, dev));
}

static bool wait_usb_hub(const std::string& bus, const char* ports,
                         std::chrono::seconds timeout)
{
    for (auto left = timeout;; --left)
    {
        if (usb_hub_exists(bus, ports))
            return true;
        if (left <= 0s)
            return false;
        std::this_thread::sleep_for(1s);
    }
}

// Reset a hub that is absent from the USB bus, and only then: a missing tty
// or a missing device behind the hub is no evidence. Anything that cannot be
// told (no bus, parent hub not ready, 12V state unknown for a hub in front
// of a PDB port) means no reset. Best effort: the result never fails the
// init.
static void recover_usb_hubs()
{
    static constexpr auto settle = 5s;
    for (const auto& hub : usb_hubs)
    {
        const auto bus = usb_bus_number(hub.controller);
        if (bus.empty())
        {
            std::cerr << std::format("{}: USB hub {}: no bus on {}, no reset\n",
                                     tag, hub.name, hub.controller);
            continue;
        }
        if (!usb_parent_ready(bus, hub.parent_ports))
        {
            std::cerr << std::format(
                "{}: USB hub {}: parent hub not ready, no reset\n", tag,
                hub.name);
            continue;
        }
        if (wait_usb_hub(bus, hub.ports, settle))
            continue;
        if (hub.pdb_behind)
        {
            const int v12 = gpio_get(pg_12v_line);
            if (v12 != 0)
            {
                std::cerr << std::format(
                    "{}: USB hub {} absent, but {} reads {}: a PDB port is "
                    "behind it, no reset\n",
                    tag, hub.name, pg_12v_line, v12);
                continue;
            }
        }
        std::cerr << std::format("{}: USB hub {} absent, pulsing {}\n", tag,
                                 hub.name, hub.reset_line);
        if (!usb_hub_reset(hub.reset_line))
        {
            std::cerr << std::format("{}: {} reset failed\n", tag,
                                     hub.reset_line);
            continue;
        }
        if (!wait_usb_hub(bus, hub.ports, usb_hub_reset_wait))
            std::cerr << std::format(
                "{}: USB hub {} still absent after its reset\n", tag, hub.name);
    }
}

// The SOCAMM select pin of each HPM has no use on this board: drive it low
// instead of leaving it to float. The two other Strata pins have no net.
static void drive_socamm_select_low()
{
    for (auto [bus, board] :
         {std::pair{hpm_b0_bus, "B0"}, std::pair{hpm_b1_bus, "B1"}})
    {
        if (!std::filesystem::exists(
                std::format("/sys/bus/i2c/drivers/pca953x/{}-0021", bus)))
            continue;
        gpio::set(std::format("{}_M0_C0_SOCAMM_DAC_SEL0-O", board).c_str(), 0);
    }
}

// The main power of the board is enabled by the power-control daemon through
// PDBn_MAIN_PWR_EN-O, which this init never drives (a CP2112 line driven
// here would also lose its pull-up default). Log what the PDB bridges report,
// for the journal: a bridge that has not enumerated reads as unavailable.
static void log_pdb_state()
{
    static constexpr std::array<const char*, 2> lines_pdb1{
        "PDB1_MAIN_PWR_OK-I", "PDB1_5V_STBY_PGOOD-I"};
    static constexpr std::array<const char*, 2> lines_pdb2{
        "PDB2_MAIN_PWR_OK-I", "PDB2_5V_STBY_PGOOD-I"};
    for (const auto* lines : {&lines_pdb1, &lines_pdb2})
        for (const char* line : *lines)
        {
            const int v = gpio_get(line);
            std::cerr << std::format("{}: {} {}\n", tag, line,
                                     v < 0 ? "unavailable" : std::to_string(v));
        }
}

int init_vr_nvl_bmc_pg556()
{
    std::cerr << std::format("{}: platform init start\n", tag);

    ehci_rebind_unbound();

    compute::create_state_dir();
    log_watchdog_cause();

    // The BMC powers up with the standby rail; there is no PDB enable to
    // drive, the PDBs only supply 12V (5V_STBY is made on the board).
    if (!compute::wait_bmc_standby_power(tag, compute::PgSource::Gpio,
                                         "STBY_POWER_PG-I", "STBY_POWER_PG-I"))
        return compute::init_failed(rtc);

    compute::wait_iox(tag, 0x20, {hpm_b0_bus, hpm_b1_bus});

    // No HMC and a fixed SMM-present strap: the bypass IOXs are always used.
    // The device tree declares two expanders on each of these buses; the
    // system expanders carry the adapter MCU reset and recovery lines.
    compute::bind_expanders(mgmt1_b0_bus, {0x20, 0x21});
    compute::bind_expanders(mgmt1_b1_bus, {0x20, 0x21});
    compute::bind_expanders(hpm_b0_bus, {0x20, 0x21});
    compute::bind_expanders(hpm_b1_bus, {0x20, 0x21});
    compute::bind_expanders(system_iox_bus, {0x20, 0x21});

    drive_socamm_select_low();

    if (!compute::wait_boards_standby_power(tag, hpm_standby_pg,
                                            compute::PgSource::Gpio) ||
        !compute::wait_boards_ready(tag, hpm_mcu_ok, "HPM_MCU_OK") ||
        !compute::wait_boards_ready(tag, hpm_cpld_ready, "CPLD_READY"))
        return compute::init_failed(rtc);

    release_adapter_mcus();

    recover_usb_hubs();

    if (!compute::check_rofs_and_rw(tag))
        return compute::init_failed(rtc);

    log_pdb_state();

    arm_gp_watchdog();
    assert_bmc_ready();
    compute::lower_bmc_ready_on_term(bmc_ready_led);

    return compute::bmc_ready(tag, rtc);
}

} // namespace nvidia
