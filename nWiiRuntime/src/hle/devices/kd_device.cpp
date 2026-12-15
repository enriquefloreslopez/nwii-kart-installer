#include "runtime/devices.h"
#include <iostream>

namespace nwii::runtime::devices {

// WiiConnect24 (KD) devices. Every retail Wii exposes them, and games such as
// Mario Kart Wii treat a failed open as a system memory error. The scheduler
// is never started here: each request reports success in the first word of
// the output buffer, as Dolphin's NetKDRequest device does, and no mail or
// download is ever performed.
class KDRequestDevice : public IDevice {
public:
    const char* get_name() const override { return "/dev/net/kd/request"; }

    int32_t ioctl(CPUContext& ctx, const IpcRequest& req) override {
        constexpr uint32_t request_generated_user_id = 0x0F;
        constexpr uint32_t request_register_user_id = 0x10;
        constexpr int32_t id_not_registered = -34;

        std::cout << "[KD] request ioctl 0x" << std::hex << req.ioctl_cmd << " req=0x" << req.req_addr
                  << " in=0x" << req.in_buf << "/" << req.in_size << " out=0x" << req.out_buf
                  << "/" << req.out_size << std::dec << std::endl;
        if (!req.out_buf || req.out_size < 4) return IPC_OK;
        for (uint32_t i = 0; i + 4 <= req.out_size; i += 4)
            ctx.mmu.write32(req.out_buf + i, 0);
        // No WiiConnect24 ID exists on this console, so report it as not
        // registered; titles then keep WiiConnect24 features disabled.
        if (req.ioctl_cmd == request_generated_user_id ||
            req.ioctl_cmd == request_register_user_id)
            ctx.mmu.write32(req.out_buf, static_cast<uint32_t>(id_not_registered));
        return IPC_OK;
    }
};

class KDTimeDevice : public IDevice {
public:
    const char* get_name() const override { return "/dev/net/kd/time"; }

    int32_t ioctl(CPUContext& ctx, const IpcRequest& req) override {
        std::cout << "[KD] time ioctl 0x" << std::hex << req.ioctl_cmd << std::dec << std::endl;
        for (uint32_t i = 0; req.out_buf && i + 4 <= req.out_size; i += 4)
            ctx.mmu.write32(req.out_buf + i, 0);
        return IPC_OK;
    }
};

std::unique_ptr<IDevice> create_kd_request_device() {
    return std::make_unique<KDRequestDevice>();
}

std::unique_ptr<IDevice> create_kd_time_device() {
    return std::make_unique<KDTimeDevice>();
}

}
