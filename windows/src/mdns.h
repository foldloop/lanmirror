#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace lanmirror {

struct DiscoveredDevice {
    std::string instance_name;
    std::string display_name;
    std::string ip;
    uint16_t port = 27183;
};

class MdnsBrowser {
public:
    MdnsBrowser() = default;
    ~MdnsBrowser();

    MdnsBrowser(const MdnsBrowser&) = delete;
    MdnsBrowser& operator=(const MdnsBrowser&) = delete;

    bool Start(HWND notify_hwnd, UINT notify_msg);
    void Stop();
    bool IsSupported() const { return supported_; }
    std::vector<DiscoveredDevice> GetDevices() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::vector<std::unique_ptr<std::shared_ptr<Impl>>> browse_holders_;
    bool supported_ = true;
};

} // namespace lanmirror
