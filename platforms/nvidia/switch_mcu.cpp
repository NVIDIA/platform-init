// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

#include "switch_mcu.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

namespace nvidia
{

namespace fs = std::filesystem;

namespace detail
{

McuConfig parse_mcu_config(std::string_view text)
{
    McuConfig config;
    const auto doc = nlohmann::json::parse(text, nullptr, false);
    if (!doc.is_object())
        return config;
    // The script's json_get_bool also takes the string "true".
    if (const auto it = doc.find("reset_pulse_high_low"); it != doc.end())
        config.pulse_high_low = (it->is_boolean() && it->get<bool>()) ||
                                *it == "true";
    const auto mcus = doc.find("mcus");
    if (mcus == doc.end() || !mcus->is_array())
        return config;
    for (const auto& mcu : *mcus)
    {
        auto field = [&mcu](const char* key) {
            const auto it = mcu.is_object() ? mcu.find(key) : mcu.end();
            return it != mcu.end() && it->is_string() ? it->get<std::string>()
                                                      : std::string{};
        };
        // The script's json_get_number: a number, compared as sysfs text.
        std::optional<std::string> present_value;
        if (const auto it =
                mcu.is_object() ? mcu.find("present_value") : mcu.end();
            it != mcu.end() && it->is_number_integer())
            present_value = std::to_string(it->get<long long>());
        config.mcus.push_back(
            {field("name"), field("reset_gpio"), field("ready_gpio"),
             field("present_attr"), std::move(present_value)});
    }
    return config;
}

char mcu_ready_level(std::string_view ready_name)
{
    return ready_name.ends_with("_L") ? '0' : '1';
}

} // namespace detail

// The hw-management link of a line points at its sysfs value file, gpio<N>
// or <line name> for a gpiochip that names its lines, so drive it through
// the link.
static std::optional<std::string> mcu_gpio_path(std::string_view gpio_dir,
                                                std::string_view name)
{
    if (name.empty() || name.find('/') != std::string_view::npos)
        return std::nullopt;
    const auto path = fs::path{gpio_dir} / name;
    std::error_code ec;
    const auto value = fs::canonical(path, ec);
    if (ec || value.filename() != "value" ||
        !value.string().starts_with("/sys/"))
        return std::nullopt;
    return path.string();
}

static std::optional<std::string> mcu_gpio_get(const std::string& path)
{
    return detail::sysfs_read(path);
}

static bool mcu_gpio_set(const std::string& path, std::string_view value)
{
    if (detail::sysfs_write(path, std::format("{}\n", value)) != 0)
    {
        std::cerr << std::format("switch_gpio_set: [warning] Failed to set "
                                 "GPIO {} value to {}\n",
                                 path, value);
        return false;
    }
    return true;
}

static void mcu_pulse(const std::string& path, bool high_low)
{
    std::string asserted = "1";
    std::string released = "0";
    if (!high_low)
    {
        const auto idle = mcu_gpio_get(path);
        if (!idle)
            return;
        asserted = *idle == "1" ? "0" : "1";
        released = *idle;
    }
    if (!mcu_gpio_set(path, asserted))
        return;
    std::this_thread::sleep_for(std::chrono::seconds{1});
    mcu_gpio_set(path, released);
}

static void mcu_wait_ready(const McuLines& mcu,
                           const std::optional<std::string>& path)
{
    if (!path)
    {
        std::cerr << std::format(
            "MCU {}: ready gpio not set up; skipping ready wait\n", mcu.name);
        return;
    }
    const std::string level(1, detail::mcu_ready_level(mcu.ready));
    for (int waited = 0; waited < 10; ++waited)
    {
        if (mcu_gpio_get(*path).value_or("") == level)
        {
            std::cerr << std::format("MCU {}: ready ({}) after {}s\n", mcu.name,
                                     mcu.ready, waited);
            return;
        }
        std::this_thread::sleep_for(std::chrono::seconds{1});
    }
    std::cerr << std::format("MCU {}: NOT ready ({}) after 10s\n", mcu.name,
                             mcu.ready);
}

// False when the MCU names a presence attribute that reads other than its
// present_value. Unset or unreadable presence counts as present.
static bool mcu_present(const McuLines& mcu, std::string_view gpio_dir)
{
    if (mcu.present_attr.empty() || !mcu.present_value ||
        mcu.present_attr.find('/') != std::string::npos)
        return true;
    const auto value =
        detail::sysfs_read((fs::path{gpio_dir} / mcu.present_attr).string());
    if (!value || *value == *mcu.present_value)
        return true;
    std::cerr << std::format("MCU {}: board not present ({}={}); skipping\n",
                             mcu.name, mcu.present_attr, *value);
    return false;
}

void hw_mgmt_mcu_reset(std::string_view config, std::string_view gpio_dir)
{
    std::error_code ec;
    if (!fs::is_regular_file(config, ec))
        return;
    std::cerr << std::format("MCU: bring-up via {}\n", config);
    std::ifstream f{std::string{config}};
    auto cfg = detail::parse_mcu_config(
        std::string{std::istreambuf_iterator<char>{f}, {}});
    std::erase_if(cfg.mcus, [gpio_dir](const McuLines& mcu) {
        return !mcu_present(mcu, gpio_dir);
    });

    // Two passes, as the script: every reset first, then every ready wait.
    for (const auto& mcu : cfg.mcus)
    {
        const auto path = mcu_gpio_path(gpio_dir, mcu.reset);
        if (!path)
        {
            std::cerr << std::format(
                "MCU {}: reset gpio not set up; skipping reset\n", mcu.name);
            continue;
        }
        std::cerr << std::format("MCU {}: pulsing reset ({}) for 1s\n",
                                 mcu.name, mcu.reset);
        mcu_pulse(*path, cfg.pulse_high_low);
    }
    for (const auto& mcu : cfg.mcus)
        mcu_wait_ready(mcu, mcu_gpio_path(gpio_dir, mcu.ready));
}

} // namespace nvidia
