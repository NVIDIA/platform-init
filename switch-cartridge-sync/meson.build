# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 NVIDIA

if platform_name in switch_cartridge_platforms
    executable(
        'switch-cartridge-sync',
        'switch_cartridge_sync.cpp',
        files(
            '../platforms/nvidia/nvidia_platform_utils.cpp',
            '../platforms/nvidia/switch_cartridge.cpp',
            '../platforms/nvidia/switch_common.cpp',
        ),
        util_srcs,
        dependencies: [gpiodcxx_dep, libsystemd_dep, i2c_dep, sdbusplus],
        include_directories: include_directories('..', '../platforms'),
        install: true,
        install_dir: get_option('libexecdir'),
    )

    install_data(
        'switch-cartridge-sync.service',
        install_dir: systemd_system_unit_dir,
    )
endif
