// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include <media/cam_sensor.h>

namespace camx {
using Bytes = std::span<const uint8_t>;
using Buffer = std::vector<uint8_t>;

enum Command : uint8_t {
    Probe = 1,
    PowerUp,
    PowerDown,
    Slave,
    RandomWrite,
    RandomRead,
    ContinuousWrite,
    ContinuousRead,
    Wait,
    FlashInit,
    FlashFire,
    FlashRer,
    FlashQuery,
    FlashWidget,
    FlashInitFire = 16,
};

template <typename T>
T read(const uint8_t* p) {
    T value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

template <typename T>
void append(Buffer& output, const T& value) {
    const auto* p = reinterpret_cast<const uint8_t*>(&value);
    output.insert(output.end(), p, p + sizeof(value));
}

// ColorOS puts the opcode and command type in bytes 2 and 3. In the
// camera-legacy UAPI they follow the widened count or slave address.
inline bool convertCommands(Bytes input, uint32_t device, Buffer& output) {
    if (device == CAM_PACKET_DEV_CSIPHY) {
        cam_csiphy_info config{};
        if (input.size() != offsetof(cam_csiphy_info, mipi_flags) && input.size() != sizeof(config))
            return false;
        std::memcpy(&config, input.data(), input.size());
        append(output, config);
        return true;
    }

    while (!input.empty()) {
        if (input.size() < 4) return false;
        const auto* p = input.data();
        const auto count = read<uint16_t>(p);
        const auto op = p[2];
        const auto type = p[3];
        size_t header = 4;
        size_t payload = 0;
        switch (type) {
            case Probe: {
                if (input.size() < sizeof(cam_cmd_probe)) return false;
                auto probe = read<cam_cmd_probe>(p);
                // Sunny and QTech describe the two-byte IMX471 ID as a byte.
                if (probe.camera_id == 1 && probe.expected_data == 0x471 &&
                    probe.reg_addr == 0x16 && probe.data_type == 1)
                    probe.data_type = 2;
                append(output, probe);
                header = sizeof(probe);
                break;
            }
            case PowerUp:
            case PowerDown:
                append(output, uint32_t(count));
                append(output, uint32_t(type) << 8);
                payload = count * sizeof(cam_power_settings);
                break;
            case Slave:
                if (device == CAM_PACKET_DEV_OIS) {
                    cam_cmd_ois_info ois{};
                    constexpr auto tail = sizeof(ois) - offsetof(cam_cmd_ois_info, ois_fw_flag);
                    if (input.size() < 4 + tail) return false;
                    ois.slave_addr = count;
                    ois.i2c_freq_mode = op;
                    ois.cmd_type = type;
                    std::memcpy(&ois.ois_fw_flag, p + 4, tail);
                    append(output, ois);
                    return true;
                }
                append(output, cam_cmd_i2c_info{count, op, type, 0});
                break;
            case RandomWrite:
            case RandomRead:
            case ContinuousWrite:
            case ContinuousRead: {
                header = sizeof(i2c_rdwr_header);
                if (input.size() < header) return false;
                i2c_rdwr_header cmd{count, op, type, p[4], p[5]};
                if (type == ContinuousRead && device == CAM_PACKET_DEV_EEPOM) {
                    if (input.size() < header + 4 || !count) return false;
                    // The IMX586 calibration map spans two 8 KiB CCI reads.
                    uint32_t addr = read<uint32_t>(p + header);
                    for (uint32_t left = count; left;) {
                        cmd.count = std::min(left, 8192u);
                        append(output, cam_cmd_i2c_continuous_rd{cmd, addr});
                        left -= cmd.count;
                        addr += cmd.count;
                    }
                    header += 4;
                    break;
                }
                append(output, cmd);
                if (type == ContinuousWrite || type == ContinuousRead) payload = 4;
                if (type != ContinuousRead) payload += count * sizeof(cam_cmd_read);
                break;
            }
            case Wait:
                if (op == 1) {
                    if (input.size() < sizeof(cam_cmd_conditional_wait)) return false;
                    auto wait = read<cam_cmd_conditional_wait>(p);
                    wait.reserved = 0;
                    wait.op_code = op;
                    wait.cmd_type = type;
                    wait.timeout = read<uint16_t>(p + 4);
                    append(output, wait);
                    header = sizeof(wait);
                } else {
                    append(output, cam_cmd_unconditional_wait{read<int16_t>(p), 0, op, type, 0});
                }
                break;
            case FlashInit:
                append(output, cam_flash_init{p[0], 0, type, 0});
                break;
            case FlashRer: {
                if (input.size() < sizeof(cam_flash_set_rer)) return false;
                auto rer = read<cam_flash_set_rer>(p);
                rer.count = count;
                rer.opcode = op;
                rer.cmd_type = type;
                rer.num_iteration = read<uint16_t>(p + 4);
                append(output, rer);
                header = sizeof(rer);
                break;
            }
            case FlashQuery:
                // The driver dispatches using the common header before
                // overwriting query_current_ma at offset 4.
                if (input.size() < sizeof(cam_flash_query_curr)) return false;
                append(output, cam_flash_query_curr{0, op, type, uint32_t(type) << 8});
                header = sizeof(cam_flash_query_curr);
                break;
            case FlashFire:
            case FlashWidget:
            case FlashInitFire:
                append(output, uint32_t(count));
                append(output, uint32_t(op) | (uint32_t(type) << 8));
                payload = CAM_FLASH_MAX_LED_TRIGGERS * sizeof(uint32_t);
                break;
            default:
                return false;
        }
        if (header + payload > input.size()) return false;
        output.insert(output.end(), p + header, p + header + payload);
        input = input.subspan(header + payload);
    }
    return true;
}
}  // namespace camx
