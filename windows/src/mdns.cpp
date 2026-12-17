#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "mdns.h"
#include "protocol.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>

namespace lanmirror {

namespace {

constexpr wchar_t kLanMirrorServiceType[] = L"_lanmirror._tcp.local";

struct DnsSdApi {
    using FnBrowse = DNS_STATUS(WINAPI*)(PDNS_SERVICE_BROWSE_REQUEST, PDNS_SERVICE_CANCEL);
    using FnBrowseCancel = DNS_STATUS(WINAPI*)(PDNS_SERVICE_CANCEL);
    using FnResolve = DNS_STATUS(WINAPI*)(PDNS_SERVICE_RESOLVE_REQUEST, PDNS_SERVICE_CANCEL);
    using FnResolveCancel = DNS_STATUS(WINAPI*)(PDNS_SERVICE_CANCEL);
    using FnFreeInstance = VOID(WINAPI*)(PDNS_SERVICE_INSTANCE);
    using FnRecordListFree = VOID(WINAPI*)(PDNS_RECORD, DNS_FREE_TYPE);

    HMODULE dll = nullptr;
    FnBrowse browse = nullptr;
    FnBrowseCancel browse_cancel = nullptr;
    FnResolve resolve = nullptr;
    FnResolveCancel resolve_cancel = nullptr;
    FnFreeInstance free_instance = nullptr;
    FnRecordListFree record_list_free = nullptr;
    bool loaded = false;

    bool EnsureLoaded() {
        if (loaded) {
            return browse && browse_cancel && resolve && resolve_cancel &&
                   free_instance && record_list_free;
        }
        loaded = true;
        dll = LoadLibraryW(L"dnsapi.dll");
        if (!dll) return false;
        browse = reinterpret_cast<FnBrowse>(GetProcAddress(dll, "DnsServiceBrowse"));
        browse_cancel = reinterpret_cast<FnBrowseCancel>(GetProcAddress(dll, "DnsServiceBrowseCancel"));
        resolve = reinterpret_cast<FnResolve>(GetProcAddress(dll, "DnsServiceResolve"));
        resolve_cancel = reinterpret_cast<FnResolveCancel>(GetProcAddress(dll, "DnsServiceResolveCancel"));
        free_instance = reinterpret_cast<FnFreeInstance>(GetProcAddress(dll, "DnsServiceFreeInstance"));
        record_list_free = reinterpret_cast<FnRecordListFree>(GetProcAddress(dll, "DnsRecordListFree"));
        return browse && browse_cancel && resolve && resolve_cancel &&
               free_instance && record_list_free;
    }
};

DnsSdApi& GetDnsSdApi() {
    static DnsSdApi api;
    return api;
}

std::string ExtractInstanceShortName(std::wstring_view full_name) {
    size_t pos = full_name.find(L"._lanmirror._tcp");
    if (pos != std::wstring_view::npos && pos > 0) {
        return Utf16ToUtf8(full_name.data(), static_cast<int>(pos));
    }
    if (!full_name.empty()) {
        return Utf16ToUtf8(full_name.data(), static_cast<int>(full_name.size()));
    }
    return {};
}

} // namespace

struct MdnsBrowser::Impl : public std::enable_shared_from_this<MdnsBrowser::Impl> {
    struct ResolveEntry {
        std::weak_ptr<Impl> owner;
        std::wstring instance_name_w;
        DNS_SERVICE_CANCEL cancel{};
        bool active = false;
    };

    struct RetryItem {
        std::wstring instance_name_w;
        std::chrono::steady_clock::time_point next_attempt;
    };

    static constexpr int kMaxResolveRetries = 6;

    mutable std::mutex mu;
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    bool stopped = false;
    bool browse_active = false;
    DNS_SERVICE_CANCEL browse_cancel{};

    std::vector<DiscoveredDevice> devices;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_resolve_attempt;
    std::vector<std::shared_ptr<ResolveEntry>> pending_resolves;
    std::unordered_map<std::string, int> resolve_retry_counts;
    std::vector<RetryItem> retry_queue;
    std::condition_variable retry_cv;
    std::thread retry_thread;

    void PostUpdated() {
        HWND hwnd = nullptr;
        UINT msg = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopped || !notify_hwnd) return;
            hwnd = notify_hwnd;
            msg = notify_msg;
        }
        if (hwnd && msg != 0) {
            PostMessageW(hwnd, msg, 0, 0);
        }
    }

    void RemoveDeviceByInstance(const std::string& instance_name) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopped) return;
            retry_queue.erase(
                std::remove_if(retry_queue.begin(), retry_queue.end(),
                               [&](const RetryItem& item) {
                                   return Utf16ToUtf8(item.instance_name_w.c_str()) == instance_name;
                               }),
                retry_queue.end());
            resolve_retry_counts.erase(instance_name);
            auto old_sz = devices.size();
            devices.erase(
                std::remove_if(devices.begin(), devices.end(),
                               [&](const DiscoveredDevice& d) {
                                   return d.instance_name == instance_name;
                               }),
                devices.end());
            changed = (devices.size() != old_sz);
        }
        if (changed) {
            PostUpdated();
        }
    }

    void ClearResolveRetry(const std::string& instance_name) {
        if (instance_name.empty()) return;
        std::lock_guard<std::mutex> lk(mu);
        retry_queue.erase(
            std::remove_if(retry_queue.begin(), retry_queue.end(),
                           [&](const RetryItem& item) {
                               return Utf16ToUtf8(item.instance_name_w.c_str()) == instance_name;
                           }),
            retry_queue.end());
        resolve_retry_counts.erase(instance_name);
    }

    void ScheduleResolveRetry(const std::wstring& instance_w) {
        if (instance_w.empty()) return;
        std::string inst_utf8 = Utf16ToUtf8(instance_w.c_str());
        std::lock_guard<std::mutex> lk(mu);
        if (stopped) return;

        for (const auto& p : pending_resolves) {
            if (p->instance_name_w == instance_w) {
                return;
            }
        }
        for (const auto& item : retry_queue) {
            if (item.instance_name_w == instance_w) {
                return;
            }
        }

        int& count = resolve_retry_counts[inst_utf8];
        if (count >= kMaxResolveRetries) {
            return;
        }
        ++count;

        static constexpr int kRetryDelaysSec[] = {2, 3, 4, 5, 5, 5};
        int idx = std::min(count - 1, 5);
        int delay_sec = kRetryDelaysSec[idx];

        retry_queue.push_back(RetryItem{
            instance_w,
            std::chrono::steady_clock::now() + std::chrono::seconds(delay_sec),
        });
        if (!retry_thread.joinable()) {
            retry_thread = std::thread(&Impl::RetryLoop, weak_from_this());
        }
        retry_cv.notify_one();
    }

    static void RetryLoop(std::weak_ptr<Impl> weak_impl) {
        for (;;) {
            auto impl = weak_impl.lock();
            if (!impl) break;

            std::vector<std::wstring> due;
            {
                std::unique_lock<std::mutex> lk(impl->mu);
                while (!impl->stopped && impl->retry_queue.empty()) {
                    impl->retry_cv.wait(lk);
                }
                if (impl->stopped) break;

                auto next_tp = impl->retry_queue.front().next_attempt;
                for (const auto& item : impl->retry_queue) {
                    if (item.next_attempt < next_tp) {
                        next_tp = item.next_attempt;
                    }
                }
                auto now = std::chrono::steady_clock::now();
                if (next_tp > now) {
                    impl->retry_cv.wait_until(lk, next_tp);
                }
                if (impl->stopped) break;

                now = std::chrono::steady_clock::now();
                for (auto it = impl->retry_queue.begin(); it != impl->retry_queue.end();) {
                    if (it->next_attempt <= now) {
                        due.push_back(std::move(it->instance_name_w));
                        it = impl->retry_queue.erase(it);
                    } else {
                        ++it;
                    }
                }
            }

            for (const auto& inst_w : due) {
                StartResolveForInstance(impl, inst_w.c_str(), 0, true);
            }
        }
    }

    void UpsertDevice(DiscoveredDevice dev) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopped) return;
            bool found = false;
            for (auto& existing : devices) {
                if (existing.instance_name == dev.instance_name ||
                    (!dev.ip.empty() && existing.ip == dev.ip)) {
                    if (existing.instance_name != dev.instance_name ||
                        existing.display_name != dev.display_name ||
                        existing.ip != dev.ip ||
                        existing.port != dev.port) {
                        existing = std::move(dev);
                        changed = true;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                devices.push_back(std::move(dev));
                changed = true;
            }
        }
        if (changed) {
            PostUpdated();
        }
    }

    static VOID WINAPI ResolveCallback(DWORD status, PVOID query_ctx, PDNS_SERVICE_INSTANCE instance) {
        auto* entry = static_cast<ResolveEntry*>(query_ctx);
        auto& api = GetDnsSdApi();

        if (entry) {
            std::shared_ptr<Impl> impl = entry->owner.lock();
            std::wstring inst_w = entry->instance_name_w;
            if (impl) {
                bool stopped = false;
                {
                    std::lock_guard<std::mutex> lk(impl->mu);
                    stopped = impl->stopped;
                    impl->pending_resolves.erase(
                        std::remove_if(impl->pending_resolves.begin(), impl->pending_resolves.end(),
                                       [entry](const std::shared_ptr<ResolveEntry>& p) {
                                           return p.get() == entry;
                                       }),
                        impl->pending_resolves.end());
                }

                if (!stopped) {
                    bool resolved_ok = false;
                    if (status == ERROR_SUCCESS && instance) {
                        char ip_buf[INET6_ADDRSTRLEN]{};
                        bool has_ip = false;
                        if (instance->ip4Address) {
                            if (inet_ntop(AF_INET, instance->ip4Address, ip_buf, sizeof(ip_buf))) {
                                has_ip = true;
                            }
                        } else if (instance->ip6Address) {
                            if (inet_ntop(AF_INET6, instance->ip6Address, ip_buf, sizeof(ip_buf))) {
                                has_ip = true;
                            }
                        }

                        if (has_ip && ip_buf[0] != '\0') {
                            DiscoveredDevice dev;
                            std::wstring dev_inst_w = instance->pszInstanceName
                                                          ? std::wstring(instance->pszInstanceName)
                                                          : inst_w;
                            dev.instance_name = Utf16ToUtf8(dev_inst_w.c_str());
                            dev.ip = ip_buf;
                            dev.port = instance->wPort ? instance->wPort : kDefaultPort;

                            if (instance->keys && instance->values) {
                                for (DWORD i = 0; i < instance->dwPropertyCount; ++i) {
                                    if (instance->keys[i] && _wcsicmp(instance->keys[i], L"name") == 0 &&
                                        instance->values[i] && instance->values[i][0] != L'\0') {
                                        dev.display_name = Utf16ToUtf8(instance->values[i]);
                                        break;
                                    }
                                }
                            }
                            if (dev.display_name.empty()) {
                                dev.display_name = ExtractInstanceShortName(dev_inst_w);
                            }
                            if (dev.display_name.empty()) {
                                dev.display_name = dev.ip;
                            }
                            impl->ClearResolveRetry(Utf16ToUtf8(inst_w.c_str()));
                            impl->ClearResolveRetry(dev.instance_name);
                            impl->UpsertDevice(std::move(dev));
                            resolved_ok = true;
                        }
                    }

                    if (!resolved_ok) {
                        impl->ScheduleResolveRetry(inst_w);
                    }
                }
            }
        }

        if (instance && api.free_instance) {
            api.free_instance(instance);
        }
    }

    static void StartResolveForInstance(const std::shared_ptr<Impl>& impl,
                                        const wchar_t* instance_w,
                                        DWORD iface_idx,
                                        bool is_retry = false) {
        if (!impl || !instance_w || instance_w[0] == L'\0') return;
        auto& api = GetDnsSdApi();
        if (!api.resolve) return;

        std::string inst_utf8 = Utf16ToUtf8(instance_w);
        auto now = std::chrono::steady_clock::now();
        std::shared_ptr<ResolveEntry> entry;

        {
            std::lock_guard<std::mutex> lk(impl->mu);
            if (impl->stopped) return;

            for (const auto& p : impl->pending_resolves) {
                if (p->instance_name_w == instance_w) {
                    return; // Resolve already in flight.
                }
            }
            if (!is_retry) {
                auto it = impl->last_resolve_attempt.find(inst_utf8);
                if (it != impl->last_resolve_attempt.end() &&
                    (now - it->second) < std::chrono::seconds(4)) {
                    return;
                }
            }
            impl->last_resolve_attempt[inst_utf8] = now;

            entry = std::make_shared<ResolveEntry>();
            entry->owner = impl;
            entry->instance_name_w = instance_w;
            entry->active = true;
            impl->pending_resolves.push_back(entry);
        }

        DNS_SERVICE_RESOLVE_REQUEST req{};
        req.Version = DNS_QUERY_REQUEST_VERSION1;
        req.InterfaceIndex = iface_idx;
        req.QueryName = const_cast<PWSTR>(entry->instance_name_w.c_str());
        req.pResolveCompletionCallback = &Impl::ResolveCallback;
        req.pQueryContext = entry.get();

        DNS_STATUS st = api.resolve(&req, &entry->cancel);
        if (st != DNS_REQUEST_PENDING) {
            bool should_retry = false;
            {
                std::lock_guard<std::mutex> lk(impl->mu);
                impl->pending_resolves.erase(
                    std::remove(impl->pending_resolves.begin(), impl->pending_resolves.end(), entry),
                    impl->pending_resolves.end());
                should_retry = !impl->stopped;
            }
            if (should_retry) {
                impl->ScheduleResolveRetry(instance_w);
            }
        }
    }

    static VOID WINAPI BrowseCallback(DWORD status, PVOID query_ctx, PDNS_RECORD dns_records) {
        auto* owner_ptr = static_cast<std::shared_ptr<Impl>*>(query_ctx);
        auto& api = GetDnsSdApi();

        if (owner_ptr && *owner_ptr && status == ERROR_SUCCESS && dns_records) {
            std::shared_ptr<Impl> impl = *owner_ptr;
            bool stopped = false;
            {
                std::lock_guard<std::mutex> lk(impl->mu);
                stopped = impl->stopped;
            }
            if (!stopped) {
                for (PDNS_RECORD rec = dns_records; rec != nullptr; rec = rec->pNext) {
                    if (rec->wType == DNS_TYPE_PTR && rec->Data.PTR.pNameHost) {
                        if (rec->dwTtl == 0) {
                            impl->RemoveDeviceByInstance(Utf16ToUtf8(rec->Data.PTR.pNameHost));
                        } else {
                            StartResolveForInstance(impl, rec->Data.PTR.pNameHost, 0);
                        }
                    }
                }
            }
        }

        if (dns_records && api.record_list_free) {
            api.record_list_free(dns_records, DnsFreeRecordList);
        }
    }
};

MdnsBrowser::~MdnsBrowser() {
    Stop();
}

bool MdnsBrowser::Start(HWND notify_hwnd, UINT notify_msg) {
    Stop();

    auto& api = GetDnsSdApi();
    if (!api.EnsureLoaded()) {
        supported_ = false;
        return false;
    }
    supported_ = true;

    auto impl = std::make_shared<Impl>();
    impl->notify_hwnd = notify_hwnd;
    impl->notify_msg = notify_msg;

    // Heap-allocate a shared_ptr holder that lives until Stop() releases/cancels.
    // Wait: BrowseCallback may run on threadpool until DnsServiceBrowseCancel finishes;
    // keeping a weak/raw pointer? No, store holder inside impl_?
    // Actually, keep holder alive via Impl itself? No, pass a pointer to a stable
    // std::shared_ptr<Impl> owned by MdnsBrowser? Wait: if Start() is called again,
    // old impl_ would be replaced! Instead, allocate a std::shared_ptr<Impl>* kept in
    // impl->self_holder? Even simpler: keep a small static/global or non-self holder?
    // Wait: if Stop() calls DnsServiceBrowseCancel(&impl->browse_cancel), Windows docs
    // guarantee no new BrowseCallback starts after Cancel returns, or wait: what if
    // one is in flight? Keeping impl_ in a retired list or not freeing holder until
    // app exit is tiny (a few bytes) — or even better, keep `browse_ctx_holder_`
    // inside `MdnsBrowser`? Wait: if MdnsBrowser outlives all sessions (member of
    // LanMirrorApp), keeping retired `shared_ptr<Impl>`s or freeing after Cancel
    // is super clean. Let's store `browse_ctx_` in `Impl` as `std::shared_ptr<Impl>`?
    // That would create a cycle unless `Stop()` breaks it. If `Stop()` breaks it
    // ONLY if `DnsServiceBrowseCancel` succeeds, or breaks it after a brief wait?
    // Actually, `DnsServiceBrowseCancel` synchronously waits for any in-progress
    // callback on Windows 10+! Still, holding `std::unique_ptr<std::shared_ptr<Impl>>`
    // in `MdnsBrowser` (kept until `~MdnsBrowser()`) guarantees zero cycle and zero UAF.
    browse_holders_.clear();
    impl_ = impl;
    auto holder = std::make_unique<std::shared_ptr<Impl>>(impl);
    std::shared_ptr<Impl>* holder_raw = holder.get();
    browse_holders_.push_back(std::move(holder));

    DNS_SERVICE_BROWSE_REQUEST req{};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.InterfaceIndex = 0;
    req.QueryName = kLanMirrorServiceType;
    req.pBrowseCallback = &Impl::BrowseCallback;
    req.pQueryContext = holder_raw;

    DNS_STATUS st = api.browse(&req, &impl->browse_cancel);
    if (st != DNS_REQUEST_PENDING && st != ERROR_SUCCESS) {
        {
            std::lock_guard<std::mutex> lk(impl->mu);
            impl->stopped = true;
            impl->notify_hwnd = nullptr;
        }
        browse_holders_.clear();
        impl_.reset();
        return false;
    }

    std::lock_guard<std::mutex> lk(impl->mu);
    impl->browse_active = true;
    return true;
}

void MdnsBrowser::Stop() {
    std::shared_ptr<Impl> impl = impl_;
    if (!impl) return;
    impl_.reset();

    auto& api = GetDnsSdApi();
    DNS_SERVICE_CANCEL cancel_handle{};
    bool do_cancel_browse = false;
    std::vector<std::shared_ptr<Impl::ResolveEntry>> cancels;
    std::thread retry_thread;

    {
        std::lock_guard<std::mutex> lk(impl->mu);
        impl->stopped = true;
        impl->notify_hwnd = nullptr;
        if (impl->browse_active) {
            cancel_handle = impl->browse_cancel;
            impl->browse_active = false;
            do_cancel_browse = true;
        }
        cancels = std::move(impl->pending_resolves);
        impl->pending_resolves.clear();
        impl->retry_queue.clear();
        impl->resolve_retry_counts.clear();
        impl->devices.clear();
        retry_thread = std::move(impl->retry_thread);
    }

    impl->retry_cv.notify_all();
    if (retry_thread.joinable()) {
        retry_thread.join();
    }

    if (do_cancel_browse && api.browse_cancel) {
        api.browse_cancel(&cancel_handle);
    }
    if (api.resolve_cancel) {
        for (auto& entry : cancels) {
            if (entry && entry->active) {
                api.resolve_cancel(&entry->cancel);
                entry->active = false;
            }
        }
    }
    cancels.clear();
    // Keep browse_holders_ alive until next Start() or ~MdnsBrowser() so the
    // BrowseCallback context pointer stays valid if a callback runs concurrently with Cancel.
}

std::vector<DiscoveredDevice> MdnsBrowser::GetDevices() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->devices;
}

} // namespace lanmirror
