// SPDX-FileCopyrightText: 2026 The LineageOS Project
// SPDX-License-Identifier: Apache-2.0

#include "CamxCommands.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/media.h>
#include <media/cam_isp.h>
#include <media/cam_req_mgr.h>
#include <memory>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_map>

namespace camx {
namespace {

constexpr uint32_t kVendorOpcodes = 9;
constexpr uint32_t kVendorProbe = CAM_SENSOR_PROBE_CMD + kVendorOpcodes;
constexpr uint32_t kReadEepromSerial = CAM_COMMON_OPCODE_BASE + 0x10;

int error(int code) {
    errno = code;
    return -1;
}

template <typename T>
int submit(int fd, uint32_t opcode, T& payload) {
    cam_control control{opcode, sizeof(payload), CAM_HANDLE_USER_POINTER, 0,
                        reinterpret_cast<uintptr_t>(&payload)};
    return ioctl(fd, VIDIOC_CAM_CONTROL, &control);
}

// Command and packet buffers are CRM allocations. The fd occupies the
// high half of their handle, as specified by GET_MEM_HANDLE.
struct Mapping {
    uint8_t* data = nullptr;
    size_t length = 0;

    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;

    bool map(uint32_t handle) {
        const int fd = GET_FD_FROM_HANDLE(handle);
        const off_t size = lseek(fd, 0, SEEK_END);
        if (size < 0) return false;
        if (!size) {
            errno = EINVAL;
            return false;
        }
        auto* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) return false;
        data = static_cast<uint8_t*>(ptr);
        length = size;
        return true;
    }

    ~Mapping() {
        if (!data) return;
        const int saved = errno;
        munmap(data, length);
        errno = saved;
    }
};

struct Allocation {
    int crm;
    cam_mem_alloc_out_params out{};
    Mapping mapping;

    explicit Allocation(int fd) : crm(fd) {}

    bool allocate(size_t len, uint32_t type) {
        cam_mem_mgr_alloc_cmd cmd{};
        cmd.flags = CAM_MEM_FLAG_KMD_ACCESS | CAM_MEM_FLAG_UMD_ACCESS | type;
        cmd.len = len;
        cmd.align = 8;
        if (submit(crm, CAM_REQ_MGR_ALLOC_BUF, cmd)) return false;
        out = cmd.out;
        return mapping.map(out.buf_handle);
    }

    ~Allocation() {
        if (!out.buf_handle) return;
        const int saved = errno;
        cam_mem_mgr_release_cmd release{static_cast<int32_t>(out.buf_handle), 0};
        submit(crm, CAM_REQ_MGR_RELEASE_BUF, release);
        close(out.fd);
        errno = saved;
    }
};

// The ISP may still refer to a packet after CONFIG_DEV returns. Mirror
// the entire packet pool until CamX releases it, preserving every offset.
struct PacketPool {
    Mapping source;
    Allocation native;
    explicit PacketPool(int crm) : native(crm) {}
};

std::mutex stateMutex;
int crmFd = -1;
std::unordered_map<uint32_t, std::shared_ptr<PacketPool>> pools;
std::unordered_map<dev_t, int> sensorFds;
std::unordered_map<dev_t, uint32_t> packetDevices;

// CamX leaves the device byte zero for sensor and actuator commands. Remember
// their media nodes across the close and reopen between enumeration and use.
void rememberEntity(const media_entity_desc& entity) {
    if (!entity.dev.major) return;
    const auto node = makedev(entity.dev.major, entity.dev.minor);
    std::lock_guard lock(stateMutex);
    switch (entity.type) {
        case CAM_SENSOR_DEVICE_TYPE:
            packetDevices[node] = CAM_PACKET_DEV_IMG_SENSOR;
            break;
        case CAM_ACTUATOR_DEVICE_TYPE:
            packetDevices[node] = CAM_PACKET_DEV_ACTUATOR;
            break;
        default:
            packetDevices.erase(node);
    }
}

uint32_t packetDevice(int fd, uint32_t opcode) {
    const auto device = opcode >> 24;
    if (device != CAM_PACKET_DEV_BASE) return device;
    struct stat st{};
    if (fstat(fd, &st)) return CAM_PACKET_DEV_BASE;
    std::lock_guard lock(stateMutex);
    auto it = packetDevices.find(st.st_rdev);
    return it == packetDevices.end() ? CAM_PACKET_DEV_BASE : it->second;
}

std::shared_ptr<PacketPool> getPool(uint32_t handle) {
    std::lock_guard lock(stateMutex);
    if (auto it = pools.find(handle); it != pools.end()) return it->second;
    auto pool = std::make_shared<PacketPool>(crmFd);
    if (!pool->source.map(handle) ||
        !pool->native.allocate(pool->source.length, CAM_MEM_FLAG_PACKET_BUF_TYPE))
        return nullptr;
    pools.emplace(handle, pool);
    return pool;
}

// The HAL closes the probe fd and opens a new fd for acquire. Keep the
// sensor subdevice open so its probe state lives until CRM teardown.
int probeSensor(int fd, cam_control& control) {
    struct stat st{};
    if (fstat(fd, &st)) return -1;
    if (ioctl(fd, VIDIOC_CAM_CONTROL, &control)) return -1;
    std::lock_guard lock(stateMutex);
    if (!sensorFds.count(st.st_rdev)) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (copy < 0) return -1;
        sensorFds.emplace(st.st_rdev, copy);
    }
    return 0;
}

template <typename T>
T* packetTable(cam_packet& packet, uint32_t offset, uint32_t count) {
    const size_t start = offsetof(cam_packet, payload) + size_t(offset);
    if (start > packet.header.size || start % alignof(T) ||
        count > (packet.header.size - start) / sizeof(T))
        return nullptr;
    return reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(&packet) + start);
}

// ColorOS puts the UBWC registers in the output planes. VFE170 on 4.19
// programs them from a generic blob before processing the image buffers.
int configureIfeUbwc(cam_packet& packet, Allocation& commands) {
    auto* io = packetTable<cam_buf_io_cfg>(packet, packet.io_configs_offset, packet.num_io_configs);
    if (!io) return error(EINVAL);
    cam_ubwc_config config{};
    for (const auto& output : std::span(io, packet.num_io_configs)) {
        if (output.direction != CAM_BUF_OUTPUT || output.resource_type != CAM_ISP_IFE_OUT_RES_FULL)
            continue;
        if (output.format != CAM_FORMAT_UBWC_TP10 && output.format != CAM_FORMAT_UBWC_NV12 &&
            output.format != CAM_FORMAT_UBWC_NV12_4R)
            continue;
        config.api_version = CAM_UBWC_CFG_VERSION_1;
        config.num_ports = 1;
        for (size_t i = 0; i < CAM_PACKET_MAX_PLANES - 1; ++i) {
            const auto& p = output.planes[i];
            config.ubwc_plane_cfg[0][i] = {
                output.resource_type, p.meta_stride, p.meta_size, p.meta_offset, p.packer_config,
                p.mode_config, 0, p.tile_config, p.h_init, p.v_init};
        }
        break;
    }
    if (!config.num_ports) return 0;

    // Both halves of a dual IFE consume the common blob during CONFIG_DEV.
    // Extend a private copy so the HAL can reuse its clock and bandwidth commands.
    auto* desc = packetTable<cam_cmd_buf_desc>(packet, packet.cmd_buf_offset, packet.num_cmd_buf);
    if (!desc) return error(EINVAL);
    for (auto& cmd : std::span(desc, packet.num_cmd_buf)) {
        if (cmd.meta_data != CAM_ISP_PACKET_META_GENERIC_BLOB_COMMON) continue;
        constexpr uint32_t header = (sizeof(config) << CAM_GENERIC_BLOB_CMDBUFFER_SIZE_SHIFT) |
                                    CAM_ISP_GENERIC_BLOB_TYPE_UBWC_CONFIG;
        constexpr size_t extra = sizeof(header) + sizeof(config);
        if (cmd.length % sizeof(uint32_t) || cmd.length > UINT32_MAX - extra) return error(EINVAL);
        Mapping input;
        if (cmd.length) {
            if (!input.map(cmd.mem_handle)) return -1;
            if (cmd.offset > input.length || cmd.length > input.length - cmd.offset)
                return error(EINVAL);
        }
        if (!commands.allocate(cmd.length + extra, CAM_MEM_FLAG_CMD_BUF_TYPE)) return -1;
        auto* dst = commands.mapping.data;
        if (cmd.length) std::memcpy(dst, input.data + cmd.offset, cmd.length);
        std::memcpy(dst + cmd.length, &header, sizeof(header));
        std::memcpy(dst + cmd.length + sizeof(header), &config, sizeof(config));
        cmd.mem_handle = commands.out.buf_handle;
        cmd.offset = 0;
        cmd.length += extra;
        cmd.size = cmd.length;
        break;
    }
    return 0;
}

int config(int fd, cam_control control) {
    bool probe = control.op_code == kVendorProbe;
    cam_config_dev_cmd cfg{};
    if (probe) {
        cfg.packet_handle = control.handle;
    } else {
        if (control.size != sizeof(cfg) || !control.handle) return error(EINVAL);
        cfg = *reinterpret_cast<cam_config_dev_cmd*>(control.handle);
    }

    auto pool = getPool(cfg.packet_handle);
    if (!pool) return -1;
    // vendor_mode sits between the standard header and the descriptor offsets.
    constexpr size_t vendorField = sizeof(uint64_t);
    constexpr size_t header = sizeof(cam_packet_header);
    if (cfg.offset >= pool->source.length) return error(EINVAL);
    const size_t remaining = pool->source.length - cfg.offset;
    auto* src = pool->source.data + cfg.offset;
    auto* dst = pool->native.mapping.data + cfg.offset;
    if (remaining < sizeof(cam_packet) + vendorField || cfg.offset % alignof(cam_packet))
        return error(EINVAL);
    auto hdr = read<cam_packet_header>(src);
    if (hdr.size > remaining || hdr.size < sizeof(cam_packet) + vendorField) return error(EINVAL);
    hdr.size -= vendorField;
    std::memcpy(dst, &hdr, header);
    std::memcpy(dst + header, src + header + vendorField, hdr.size - header);
    auto* packet = reinterpret_cast<cam_packet*>(dst);
    cfg.packet_handle = pool->native.out.buf_handle;

    // The kernel consumes sensor commands and IFE generic blobs synchronously.
    Allocation commands(pool->native.crm);
    Mapping query;
    uint32_t querySrc = 0, queryDst = 0;
    const uint32_t device = probe ? CAM_PACKET_DEV_IMG_SENSOR : packetDevice(fd, hdr.op_code);
    if (device == CAM_PACKET_DEV_IFE) {
        if (configureIfeUbwc(*packet, commands)) return -1;
    } else if (device == CAM_PACKET_DEV_IMG_SENSOR || device == CAM_PACKET_DEV_ACTUATOR ||
               device == CAM_PACKET_DEV_EEPOM || device == CAM_PACKET_DEV_OIS ||
               device == CAM_PACKET_DEV_CSIPHY || device == CAM_PACKET_DEV_FLASH) {
        auto* desc = packetTable<cam_cmd_buf_desc>(*packet, packet->cmd_buf_offset,
                                                   packet->num_cmd_buf);
        if (!desc) return error(EINVAL);
        Buffer buffer;
        for (size_t i = 0; i < packet->num_cmd_buf; ++i) {
            auto& cmd = desc[i];
            if (!cmd.length) continue;
            Mapping input;
            if (!input.map(cmd.mem_handle)) return -1;
            if (cmd.offset > input.length || cmd.length > input.length - cmd.offset)
                return error(EINVAL);
            Bytes bytes(input.data + cmd.offset, cmd.length);
            if (device == CAM_PACKET_DEV_FLASH && bytes.size() >= sizeof(cam_flash_query_curr) &&
                bytes[3] == FlashQuery) {
                if (query.data || !query.map(cmd.mem_handle)) return error(EINVAL);
                querySrc = cmd.offset + offsetof(cam_flash_query_curr, query_current_ma);
                queryDst = buffer.size() + offsetof(cam_flash_query_curr, query_current_ma);
            }
            cmd.offset = buffer.size();
            if (!convertCommands(bytes, device, buffer)) return error(EINVAL);
            cmd.length = cmd.size = buffer.size() - cmd.offset;
        }
        if (!buffer.empty()) {
            if (!commands.allocate(buffer.size(), CAM_MEM_FLAG_CMD_BUF_TYPE)) return -1;
            std::memcpy(commands.mapping.data, buffer.data(), buffer.size());
            for (size_t i = 0; i < packet->num_cmd_buf; ++i)
                if (desc[i].length) desc[i].mem_handle = commands.out.buf_handle;
        }
    }

    if (probe) {
        control.op_code = CAM_SENSOR_PROBE_CMD;
        control.handle = cfg.packet_handle;
        return probeSensor(fd, control);
    }
    int ret = submit(fd, CAM_CONFIG_DEV, cfg);
    if (!ret && query.data)
        std::memcpy(query.data + querySrc, commands.mapping.data + queryDst, sizeof(uint32_t));
    return ret;
}

int requestManager(int fd, cam_control control) {
    control.op_code -= kVendorOpcodes;
    const auto* src = reinterpret_cast<const uint8_t*>(control.handle);
    if (!src) return error(EINVAL);

    // Both structures gained two timeout fields immediately before
    // their final eight bytes. Zero asks CRM to use its default timeouts.
    if (control.op_code == CAM_REQ_MGR_SCHED_REQ || control.op_code == CAM_REQ_MGR_LINK_CONTROL) {
        static_assert(offsetof(cam_req_mgr_sched_request, req_id) == 24);
        static_assert(offsetof(cam_req_mgr_link_control, link_hdls) == 24);
        if (control.size == 24) {
            uint64_t native[4] = {};
            std::memcpy(native, src, 16);
            std::memcpy(native + 3, src + 16, 8);
            return submit(fd, control.op_code, native);
        }
    }
    if (control.op_code == CAM_REQ_MGR_RELEASE_BUF &&
        control.size == sizeof(cam_mem_mgr_release_cmd)) {
        std::lock_guard lock(stateMutex);
        pools.erase(read<cam_mem_mgr_release_cmd>(src).buf_handle);
    }
    int ret = ioctl(fd, VIDIOC_CAM_CONTROL, &control);
    if (!ret && control.op_code == CAM_REQ_MGR_ALLOC_BUF) {
        std::lock_guard lock(stateMutex);
        crmFd = fd;
    }
    return ret;
}

}  // namespace

// Only camera.qcom.so imports these names. Other HALs continue to call libc.
extern "C" int camio(int fd, unsigned int request, void* arg) {
    if (request == MEDIA_IOC_ENUM_ENTITIES && arg) {
        int ret = ioctl(fd, request, arg);
        if (!ret) rememberEntity(*static_cast<const media_entity_desc*>(arg));
        return ret;
    }
    if (request != VIDIOC_CAM_CONTROL || !arg) return ioctl(fd, request, arg);
    auto control = *static_cast<cam_control*>(arg);
    if (control.op_code >= CAM_REQ_MGR_CREATE_SESSION + kVendorOpcodes &&
        control.op_code <= CAM_REQ_MGR_REQUEST_DUMP + kVendorOpcodes)
        return requestManager(fd, control);
    switch (control.op_code) {
        case kVendorProbe:
        case CAM_CONFIG_DEV:
            return config(fd, control);
        case CAM_CONFIG_DEV_EXTERNAL: {
            if (!control.handle || control.size != sizeof(cam_config_dev_cmd)) return error(EINVAL);
            auto cfg = *reinterpret_cast<cam_config_dev_cmd*>(control.handle);
            if (!cfg.packet_handle) return error(EINVAL);
            cam_csiphy_info info{};
            std::memcpy(&info, reinterpret_cast<void*>(cfg.packet_handle),
                        offsetof(cam_csiphy_info, mipi_flags));
            cfg.packet_handle = reinterpret_cast<uintptr_t>(&info);
            return submit(fd, CAM_CONFIG_DEV_EXTERNAL, cfg);
        }
        case kReadEepromSerial:
            return error(EOPNOTSUPP);
        default:
            return ioctl(fd, request, arg);
    }
}

extern "C" int camcl(int fd) {
    {
        std::lock_guard lock(stateMutex);
        if (fd >= 0 && fd == crmFd) {
            for (auto [_, sensor] : sensorFds) close(sensor);
            sensorFds.clear();
            pools.clear();
            crmFd = -1;
        }
    }
    return close(fd);
}
}  // namespace camx
